/* Reading events: iCalendar expansion (libical), CalDAV discovery and calendar-query (Google and plain CalDAV
 * accounts) and Microsoft Graph's calendarView (Microsoft 365). Everything here runs in a worker thread and
 * touches no shared state. Authorization values are passed through to the account's server and never logged. */
#include "calendar.h"

#include <json-glib/json-glib.h>
#include <libical/ical.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <string.h>

/* libical 4 renamed the duration helper. */
#if defined(ICAL_MAJOR_VERSION) && ICAL_MAJOR_VERSION >= 4
#define duration_seconds(d) icaldurationtype_as_seconds(d)
#define ICAL_SPAN_CONST const
#else
#define duration_seconds(d) icaldurationtype_as_int(d)
#define ICAL_SPAN_CONST
#endif

G_DEFINE_QUARK(stillo-calendar-error-quark, st_error)

StEvent *st_event_new(const char *uid, const char *title, const char *location, const char *calendar,
                      const char *color, gint64 start, gint64 end, gboolean all_day) {
    StEvent *e = g_new0(StEvent, 1);
    e->uid = g_strdup(uid ? uid : "");
    e->title = g_strdup(title && *title ? title : "(No title)");
    e->location = g_strdup(location ? location : "");
    e->calendar = g_strdup(calendar ? calendar : "");
    e->color = g_strdup(color ? color : "");
    e->start = start;
    e->end = end > start ? end : start;
    e->all_day = all_day;
    return e;
}

void st_event_free(gpointer data) {
    StEvent *e = data;
    if (!e) return;
    g_free(e->uid); g_free(e->title); g_free(e->location); g_free(e->calendar); g_free(e->color);
    g_free(e);
}

/* ---- iCalendar ---- */

/* An all-day event's dates, given as midnight UTC, become midnight in the local time zone. */
static gint64 local_day(gint64 utc_midnight, int add_days) {
    GDateTime *utc = g_date_time_new_from_unix_utc(utc_midnight);
    GDateTime *local = g_date_time_new_local(g_date_time_get_year(utc), g_date_time_get_month(utc),
                                             g_date_time_get_day_of_month(utc), 0, 0, 0);
    GDateTime *moved = g_date_time_add_days(local, add_days);
    gint64 seconds = g_date_time_to_unix(moved);
    g_date_time_unref(moved);
    g_date_time_unref(local);
    g_date_time_unref(utc);
    return seconds;
}

static gint64 when(icalproperty *prop, icalcomponent *comp) {
    struct icaltimetype t = icalproperty_get_datetime_with_component(prop, comp);
    if (icaltime_is_null_time(t)) return 0;
    if (t.is_date) return (gint64)icaltime_as_timet_with_zone(t, icaltimezone_get_utc_timezone());
    const icaltimezone *zone = t.zone ? t.zone : NULL;
    if (!zone && !icaltime_is_utc(t)) {
        /* Floating time: the wall clock wherever the viewer is. */
        GDateTime *local = g_date_time_new_local(t.year, t.month, t.day, t.hour, t.minute, t.second);
        gint64 seconds = g_date_time_to_unix(local);
        g_date_time_unref(local);
        return seconds;
    }
    return (gint64)icaltime_as_timet_with_zone(t, zone ? zone : icaltimezone_get_utc_timezone());
}

typedef struct {
    GPtrArray *out;
    const char *calendar, *color, *uid, *title, *location;
    GHashTable *overrides; /* "uid\nrecurrence start" of instances changed on their own */
    gboolean all_day, floating;
    gint64 master_start, offset;
    gint64 from, to;
} Expand;

static void add_occurrence(Expand *x, gint64 start, gint64 end) {
    if (x->all_day) {
        int days = (int)((end - start + 43200) / 86400);
        if (days < 1) days = 1;
        gint64 day = local_day(start, 0);
        end = local_day(start, days);
        start = day;
    }
    if (end <= x->from || start >= x->to) {
        if (!(end == start && start >= x->from && start < x->to)) return;
    }
    char *uid = g_strdup_printf("%s@%" G_GINT64_FORMAT, x->uid, start);
    g_ptr_array_add(x->out, st_event_new(uid, x->title, x->location, x->calendar, x->color, start, end, x->all_day));
    g_free(uid);
}

static void occurrence(icalcomponent *comp, ICAL_SPAN_CONST struct icaltime_span *span, void *data) {
    (void)comp;
    Expand *x = data;
    gint64 start = (gint64)span->start, end = (gint64)span->end;
    char *key = g_strdup_printf("%s\n%" G_GINT64_FORMAT, x->uid, start - x->offset);
    gboolean replaced = g_hash_table_contains(x->overrides, key);
    g_free(key);
    if (replaced) return;
    add_occurrence(x, start + x->offset, end + x->offset);
}

static gboolean cancelled(icalcomponent *comp) {
    icalproperty *status = icalcomponent_get_first_property(comp, ICAL_STATUS_PROPERTY);
    return status && icalproperty_get_status(status) == ICAL_STATUS_CANCELLED;
}

static void fill_texts(Expand *x, icalcomponent *comp) {
    x->uid = icalcomponent_get_uid(comp);
    if (!x->uid) x->uid = "";
    x->title = icalcomponent_get_summary(comp);
    x->location = icalcomponent_get_location(comp);
}

void st_ics_expand(const char *ics, const char *calendar, const char *color, gint64 from, gint64 to, GPtrArray *out) {
    if (!ics || !*ics) return;
    icalcomponent *root = icalparser_parse_string(ics);
    if (!root) return;
    Expand x = {.out = out, .calendar = calendar, .color = color, .from = from, .to = to,
                .overrides = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL)};
    icalcomponent *events = root;
    if (icalcomponent_isa(root) != ICAL_VEVENT_COMPONENT && icalcomponent_isa(root) != ICAL_VCALENDAR_COMPONENT) {
        icalcomponent_free(root);
        g_hash_table_destroy(x.overrides);
        return;
    }
    /* Pass 1: instances that replace one occurrence of a series. */
    for (icalcomponent *c = icalcomponent_isa(root) == ICAL_VEVENT_COMPONENT ? root
                          : icalcomponent_get_first_component(events, ICAL_VEVENT_COMPONENT);
         c; c = icalcomponent_isa(root) == ICAL_VEVENT_COMPONENT ? NULL
                : icalcomponent_get_next_component(events, ICAL_VEVENT_COMPONENT)) {
        icalproperty *rid = icalcomponent_get_first_property(c, ICAL_RECURRENCEID_PROPERTY);
        if (!rid) continue;
        const char *uid = icalcomponent_get_uid(c);
        g_hash_table_add(x.overrides, g_strdup_printf("%s\n%" G_GINT64_FORMAT, uid ? uid : "", when(rid, c)));
        icalproperty *dtstart = icalcomponent_get_first_property(c, ICAL_DTSTART_PROPERTY);
        if (!dtstart || cancelled(c)) continue;
        fill_texts(&x, c);
        struct icaltimetype t = icalproperty_get_datetime_with_component(dtstart, c);
        x.all_day = t.is_date;
        gint64 start = when(dtstart, c), end = start;
        icalproperty *dtend = icalcomponent_get_first_property(c, ICAL_DTEND_PROPERTY);
        icalproperty *duration = icalcomponent_get_first_property(c, ICAL_DURATION_PROPERTY);
        if (dtend) end = when(dtend, c);
        else if (duration) end = start + duration_seconds(icalproperty_get_duration(duration));
        else if (x.all_day) end = start + 86400;
        add_occurrence(&x, start, end);
    }
    /* Pass 2: plain events and series. */
    struct icaltimetype range_start = icaltime_from_timet_with_zone(from - 86400 * 2, 0, icaltimezone_get_utc_timezone());
    struct icaltimetype range_end = icaltime_from_timet_with_zone(to + 86400 * 2, 0, icaltimezone_get_utc_timezone());
    for (icalcomponent *c = icalcomponent_isa(root) == ICAL_VEVENT_COMPONENT ? root
                          : icalcomponent_get_first_component(events, ICAL_VEVENT_COMPONENT);
         c; c = icalcomponent_isa(root) == ICAL_VEVENT_COMPONENT ? NULL
                : icalcomponent_get_next_component(events, ICAL_VEVENT_COMPONENT)) {
        if (icalcomponent_get_first_property(c, ICAL_RECURRENCEID_PROPERTY) || cancelled(c)) continue;
        icalproperty *dtstart = icalcomponent_get_first_property(c, ICAL_DTSTART_PROPERTY);
        if (!dtstart) continue;
        fill_texts(&x, c);
        struct icaltimetype t = icalproperty_get_datetime_with_component(dtstart, c);
        x.all_day = t.is_date;
        /* libical spans floating times as UTC; shift them so they keep their wall-clock time here. */
        x.offset = 0;
        if (!t.is_date && !t.zone && !icaltime_is_utc(t))
            x.offset = when(dtstart, c) - (gint64)icaltime_as_timet_with_zone(t, icaltimezone_get_utc_timezone());
        if (!icalcomponent_get_first_property(c, ICAL_RRULE_PROPERTY) &&
            !icalcomponent_get_first_property(c, ICAL_RDATE_PROPERTY)) {
            gint64 start = when(dtstart, c), end = start;
            icalproperty *dtend = icalcomponent_get_first_property(c, ICAL_DTEND_PROPERTY);
            icalproperty *duration = icalcomponent_get_first_property(c, ICAL_DURATION_PROPERTY);
            if (dtend) end = when(dtend, c);
            else if (duration) end = start + duration_seconds(icalproperty_get_duration(duration));
            else if (x.all_day) end = start + 86400;
            add_occurrence(&x, start, end);
            continue;
        }
        icalcomponent_foreach_recurrence(c, range_start, range_end, occurrence, &x);
    }
    g_hash_table_destroy(x.overrides);
    icalcomponent_free(root);
}

/* ---- HTTP ---- */

static GBytes *request(SoupSession *session, const char *method, const char *url, const char *auth,
                       const char *depth, const char *body, const char *prefer, guint *status, GError **error) {
    SoupMessage *msg = soup_message_new(method, url);
    if (!msg) {
        g_set_error(error, ST_ERROR, ST_ERROR_HTTP, "Bad address for the calendar server");
        return NULL;
    }
    SoupMessageHeaders *headers = soup_message_get_request_headers(msg);
    if (auth) soup_message_headers_replace(headers, "Authorization", auth);
    if (depth) soup_message_headers_replace(headers, "Depth", depth);
    if (prefer) soup_message_headers_replace(headers, "Prefer", prefer);
    if (body) {
        GBytes *bytes = g_bytes_new(body, strlen(body));
        soup_message_set_request_body_from_bytes(msg, "application/xml; charset=utf-8", bytes);
        g_bytes_unref(bytes);
    }
    GBytes *reply = soup_session_send_and_read(session, msg, NULL, error);
    *status = soup_message_get_status(msg);
    if (reply && (*status == 401 || *status == 403)) {
        g_set_error(error, ST_ERROR, ST_ERROR_AUTH, "The server turned down the sign-in (HTTP %u)", *status);
        g_clear_pointer(&reply, g_bytes_unref);
    } else if (reply && (*status < 200 || *status >= 300)) {
        g_set_error(error, ST_ERROR, ST_ERROR_HTTP, "The calendar server answered HTTP %u", *status);
        g_clear_pointer(&reply, g_bytes_unref);
    }
    g_object_unref(msg);
    return reply;
}

/* ---- CalDAV ---- */

typedef struct {
    char *url, *name, *color;
} Collection;

static void collection_free(gpointer data) {
    Collection *c = data;
    g_free(c->url); g_free(c->name); g_free(c->color);
    g_free(c);
}

static xmlXPathContext *xpath_for(GBytes *reply, xmlDoc **doc) {
    gsize size;
    const char *data = g_bytes_get_data(reply, &size);
    *doc = xmlReadMemory(data, (int)size, "reply.xml", NULL, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!*doc) return NULL;
    xmlXPathContext *ctx = xmlXPathNewContext(*doc);
    xmlXPathRegisterNs(ctx, BAD_CAST "d", BAD_CAST "DAV:");
    xmlXPathRegisterNs(ctx, BAD_CAST "c", BAD_CAST "urn:ietf:params:xml:ns:caldav");
    xmlXPathRegisterNs(ctx, BAD_CAST "a", BAD_CAST "http://apple.com/ns/ical/");
    return ctx;
}

static char *xpath_text(xmlXPathContext *ctx, xmlNode *node, const char *path) {
    xmlXPathObject *found = xmlXPathNodeEval(node, BAD_CAST path, ctx);
    char *text = NULL;
    if (found && found->nodesetval && found->nodesetval->nodeNr > 0) {
        xmlChar *content = xmlNodeGetContent(found->nodesetval->nodeTab[0]);
        if (content) text = g_strstrip(g_strdup((const char *)content));
        xmlFree(content);
    }
    if (found) xmlXPathFreeObject(found);
    return text;
}

static gboolean xpath_has(xmlXPathContext *ctx, xmlNode *node, const char *path) {
    xmlXPathObject *found = xmlXPathNodeEval(node, BAD_CAST path, ctx);
    gboolean has = found && found->nodesetval && found->nodesetval->nodeNr > 0;
    if (found) xmlXPathFreeObject(found);
    return has;
}

static char *resolve(const char *base, const char *href) {
    if (!href || !*href) return NULL;
    return g_uri_resolve_relative(base, href, G_URI_FLAGS_NONE, NULL);
}

#define PROPFIND_HEAD "<?xml version=\"1.0\" encoding=\"utf-8\"?><d:propfind xmlns:d=\"DAV:\" " \
                      "xmlns:c=\"urn:ietf:params:xml:ns:caldav\" xmlns:a=\"http://apple.com/ns/ical/\"><d:prop>"
#define PROPFIND_TAIL "</d:prop></d:propfind>"

/* Finds the calendar home from a principal, a home or a calendar URL. */
static char *find_home(SoupSession *session, const char *url, const char *auth, gboolean *is_calendar, GError **error) {
    guint status;
    GBytes *reply = request(session, "PROPFIND", url, auth, "0",
        PROPFIND_HEAD "<d:resourcetype/><d:current-user-principal/><c:calendar-home-set/>" PROPFIND_TAIL,
        NULL, &status, error);
    if (!reply) return NULL;
    xmlDoc *doc;
    xmlXPathContext *ctx = xpath_for(reply, &doc);
    g_bytes_unref(reply);
    if (!ctx) {
        g_set_error(error, ST_ERROR, ST_ERROR_PARSE, "The calendar server sent an unreadable answer");
        if (doc) xmlFreeDoc(doc);
        return NULL;
    }
    xmlNode *top = xmlDocGetRootElement(doc);
    *is_calendar = xpath_has(ctx, top, "//d:resourcetype/c:calendar");
    char *home = xpath_text(ctx, top, "//c:calendar-home-set/d:href");
    char *principal = home ? NULL : xpath_text(ctx, top, "//d:current-user-principal/d:href");
    xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);
    char *result = NULL;
    if (home) result = resolve(url, home);
    else if (principal && !*is_calendar) {
        char *principal_url = resolve(url, principal);
        gboolean ignored;
        if (principal_url && g_strcmp0(principal_url, url) != 0)
            result = find_home(session, principal_url, auth, &ignored, NULL);
        g_free(principal_url);
    }
    g_free(home);
    g_free(principal);
    return result ? result : g_strdup(url);
}

static GPtrArray *list_calendars(SoupSession *session, const char *home, const char *auth, GError **error) {
    guint status;
    GBytes *reply = request(session, "PROPFIND", home, auth, "1",
        PROPFIND_HEAD "<d:resourcetype/><d:displayname/><a:calendar-color/><c:supported-calendar-component-set/>"
        PROPFIND_TAIL, NULL, &status, error);
    if (!reply) return NULL;
    xmlDoc *doc;
    xmlXPathContext *ctx = xpath_for(reply, &doc);
    g_bytes_unref(reply);
    GPtrArray *found = g_ptr_array_new_with_free_func(collection_free);
    if (!ctx) {
        if (doc) xmlFreeDoc(doc);
        return found;
    }
    xmlXPathObject *responses = xmlXPathEvalExpression(BAD_CAST "//d:response", ctx);
    for (int i = 0; responses && responses->nodesetval && i < responses->nodesetval->nodeNr; i++) {
        xmlNode *r = responses->nodesetval->nodeTab[i];
        if (!xpath_has(ctx, r, ".//d:resourcetype/c:calendar")) continue;
        /* Skip task-only lists. */
        if (xpath_has(ctx, r, ".//c:supported-calendar-component-set/c:comp") &&
            !xpath_has(ctx, r, ".//c:supported-calendar-component-set/c:comp[@name='VEVENT']")) continue;
        char *href = xpath_text(ctx, r, "d:href");
        Collection *c = g_new0(Collection, 1);
        c->url = resolve(home, href);
        c->name = xpath_text(ctx, r, ".//d:displayname");
        c->color = xpath_text(ctx, r, ".//a:calendar-color");
        if (c->color && strlen(c->color) == 9) c->color[7] = 0; /* #rrggbbaa */
        g_free(href);
        if (c->url) g_ptr_array_add(found, c);
        else collection_free(c);
    }
    if (responses) xmlXPathFreeObject(responses);
    xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);
    return found;
}

static char *ical_stamp(gint64 t) {
    GDateTime *d = g_date_time_new_from_unix_utc(t);
    char *s = g_date_time_format(d, "%Y%m%dT%H%M%SZ");
    g_date_time_unref(d);
    return s;
}

static gboolean query_collection(SoupSession *session, Collection *c, const char *auth, gint64 from, gint64 to,
                                 GPtrArray *out, GError **error) {
    char *a = ical_stamp(from), *b = ical_stamp(to);
    char *body = g_strdup_printf(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
        "<d:prop><d:getetag/><c:calendar-data/></d:prop>"
        "<c:filter><c:comp-filter name=\"VCALENDAR\"><c:comp-filter name=\"VEVENT\">"
        "<c:time-range start=\"%s\" end=\"%s\"/></c:comp-filter></c:comp-filter></c:filter></c:calendar-query>", a, b);
    g_free(a);
    g_free(b);
    guint status;
    GBytes *reply = request(session, "REPORT", c->url, auth, "1", body, NULL, &status, error);
    g_free(body);
    if (!reply) return FALSE;
    xmlDoc *doc;
    xmlXPathContext *ctx = xpath_for(reply, &doc);
    g_bytes_unref(reply);
    if (!ctx) {
        if (doc) xmlFreeDoc(doc);
        g_set_error(error, ST_ERROR, ST_ERROR_PARSE, "The calendar server sent an unreadable answer");
        return FALSE;
    }
    xmlXPathObject *data = xmlXPathEvalExpression(BAD_CAST "//c:calendar-data", ctx);
    char *name = c->name && *c->name ? c->name : NULL;
    for (int i = 0; data && data->nodesetval && i < data->nodesetval->nodeNr; i++) {
        xmlChar *ics = xmlNodeGetContent(data->nodesetval->nodeTab[i]);
        if (ics) st_ics_expand((const char *)ics, name ? name : "Calendar", c->color, from, to, out);
        xmlFree(ics);
    }
    if (data) xmlXPathFreeObject(data);
    xmlXPathFreeContext(ctx);
    xmlFreeDoc(doc);
    return TRUE;
}

GPtrArray *st_fetch_caldav(SoupSession *session, const char *start_url, const char *fallback_url, const char *auth,
                           gint64 from, gint64 to, GError **error) {
    gboolean is_calendar = FALSE;
    GError *local = NULL;
    char *home = find_home(session, start_url, auth, &is_calendar, &local);
    if (!home && fallback_url && !g_error_matches(local, ST_ERROR, ST_ERROR_AUTH)) {
        g_clear_error(&local);
        home = find_home(session, fallback_url, auth, &is_calendar, &local);
    }
    if (!home) {
        g_propagate_error(error, local);
        return NULL;
    }
    GPtrArray *calendars;
    if (is_calendar) {
        calendars = g_ptr_array_new_with_free_func(collection_free);
        Collection *c = g_new0(Collection, 1);
        c->url = g_strdup(home);
        g_ptr_array_add(calendars, c);
    } else {
        GError *listing = NULL;
        calendars = list_calendars(session, home, auth, &listing);
        /* A home that will not list (other than for a sign-in problem) still leaves the main calendar. */
        if (!calendars && fallback_url && !g_error_matches(listing, ST_ERROR, ST_ERROR_AUTH)) {
            g_clear_error(&listing);
            calendars = g_ptr_array_new_with_free_func(collection_free);
        }
        if (listing) g_propagate_error(error, listing);
    }
    g_free(home);
    if (!calendars) return NULL;
    /* Nothing listed (Google can be terse): read the main calendar directly. */
    if (!calendars->len && fallback_url) {
        Collection *c = g_new0(Collection, 1);
        c->url = g_strdup(fallback_url);
        g_ptr_array_add(calendars, c);
    }
    GPtrArray *events = g_ptr_array_new_with_free_func(st_event_free);
    for (guint i = 0; i < calendars->len; i++) {
        GError *one = NULL;
        if (!query_collection(session, g_ptr_array_index(calendars, i), auth, from, to, events, &one)) {
            /* A sign-in problem ends the sync; one unreadable calendar does not. */
            if (g_error_matches(one, ST_ERROR, ST_ERROR_AUTH)) {
                g_propagate_error(error, one);
                g_ptr_array_unref(events);
                g_ptr_array_unref(calendars);
                return NULL;
            }
            g_clear_error(&one);
        }
    }
    g_ptr_array_unref(calendars);
    return events;
}

/* ---- Microsoft Graph ---- */

static JsonNode *get_json(SoupSession *session, const char *url, const char *auth, GError **error) {
    guint status;
    GBytes *reply = request(session, "GET", url, auth, NULL, NULL, "outlook.timezone=\"UTC\"", &status, error);
    if (!reply) return NULL;
    JsonParser *parser = json_parser_new();
    gsize size;
    const char *data = g_bytes_get_data(reply, &size);
    JsonNode *root = NULL;
    if (json_parser_load_from_data(parser, data, (gssize)size, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
        root = json_node_copy(json_parser_get_root(parser));
    else g_set_error(error, ST_ERROR, ST_ERROR_PARSE, "Microsoft sent an unreadable answer");
    g_object_unref(parser);
    g_bytes_unref(reply);
    return root;
}

static char *iso(gint64 t) {
    GDateTime *d = g_date_time_new_from_unix_utc(t);
    char *s = g_date_time_format(d, "%Y-%m-%dT%H:%M:%SZ");
    g_date_time_unref(d);
    return s;
}

/* Graph's "dateTime" carries no zone; the Prefer header asked for UTC. */
static gint64 graph_time(JsonObject *event, const char *member, gboolean all_day) {
    JsonObject *o = json_object_has_member(event, member) ? json_object_get_object_member(event, member) : NULL;
    const char *text = o && json_object_has_member(o, "dateTime") ? json_object_get_string_member(o, "dateTime") : NULL;
    if (!text) return 0;
    GTimeZone *utc = g_time_zone_new_utc();
    GDateTime *d = g_date_time_new_from_iso8601(text, utc);
    g_time_zone_unref(utc);
    if (!d) return 0;
    gint64 seconds;
    if (all_day) {
        GDateTime *local = g_date_time_new_local(g_date_time_get_year(d), g_date_time_get_month(d),
                                                 g_date_time_get_day_of_month(d), 0, 0, 0);
        seconds = g_date_time_to_unix(local);
        g_date_time_unref(local);
    } else {
        seconds = g_date_time_to_unix(d);
    }
    g_date_time_unref(d);
    return seconds;
}

static const char *member_string(JsonObject *o, const char *name) {
    JsonNode *n = o ? json_object_get_member(o, name) : NULL;
    return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL;
}

/* Outlook's named calendar colors. */
static const char *named_color(const char *name) {
    static const char *const map[][2] = {
        {"lightBlue", "#3a96dd"}, {"lightGreen", "#6bb700"}, {"lightOrange", "#ff8c00"}, {"lightGray", "#8a8886"},
        {"lightYellow", "#e3b505"}, {"lightTeal", "#00b7c3"}, {"lightPink", "#e3008c"}, {"lightBrown", "#a0522d"},
        {"lightRed", "#d13438"}, {"maxColor", "#0078d4"}, {"auto", "#0078d4"}};
    for (gsize i = 0; name && i < G_N_ELEMENTS(map); i++)
        if (g_str_equal(name, map[i][0])) return map[i][1];
    return "#0078d4";
}

GPtrArray *st_fetch_graph(SoupSession *session, const char *graph_url, const char *auth, gint64 from, gint64 to,
                          GError **error) {
    char *url = g_strdup_printf("%s/me/calendars?$select=id,name,hexColor,color&$top=100", graph_url);
    JsonNode *root = get_json(session, url, auth, error);
    g_free(url);
    if (!root) return NULL;
    GPtrArray *events = g_ptr_array_new_with_free_func(st_event_free);
    JsonArray *calendars = json_object_has_member(json_node_get_object(root), "value")
                         ? json_object_get_array_member(json_node_get_object(root), "value") : NULL;
    char *a = iso(from), *b = iso(to);
    for (guint i = 0; calendars && i < json_array_get_length(calendars); i++) {
        JsonObject *cal = json_array_get_object_element(calendars, i);
        const char *id = member_string(cal, "id"), *name = member_string(cal, "name");
        const char *color = member_string(cal, "hexColor");
        if (!id) continue;
        if (!color || !*color) color = named_color(member_string(cal, "color"));
        char *escaped = g_uri_escape_string(id, NULL, FALSE);
        char *next = g_strdup_printf("%s/me/calendars/%s/calendarView?startDateTime=%s&endDateTime=%s"
                                     "&$select=id,subject,start,end,isAllDay,location,isCancelled&$top=200",
                                     graph_url, escaped, a, b);
        g_free(escaped);
        for (int page = 0; next && page < 20; page++) {
            GError *one = NULL;
            JsonNode *view = get_json(session, next, auth, &one);
            g_clear_pointer(&next, g_free);
            if (!view) {
                if (g_error_matches(one, ST_ERROR, ST_ERROR_AUTH)) {
                    g_propagate_error(error, one);
                    g_ptr_array_unref(events);
                    events = NULL;
                    break;
                }
                g_clear_error(&one);
                break;
            }
            JsonObject *o = json_node_get_object(view);
            JsonArray *items = json_object_has_member(o, "value") ? json_object_get_array_member(o, "value") : NULL;
            for (guint k = 0; items && k < json_array_get_length(items); k++) {
                JsonObject *e = json_array_get_object_element(items, k);
                if (json_object_has_member(e, "isCancelled") && json_object_get_boolean_member(e, "isCancelled")) continue;
                gboolean all_day = json_object_has_member(e, "isAllDay") && json_object_get_boolean_member(e, "isAllDay");
                JsonObject *where = json_object_has_member(e, "location") ? json_object_get_object_member(e, "location") : NULL;
                g_ptr_array_add(events, st_event_new(member_string(e, "id"), member_string(e, "subject"),
                    member_string(where, "displayName"), name ? name : "Calendar", color,
                    graph_time(e, "start", all_day), graph_time(e, "end", all_day), all_day));
            }
            const char *more = member_string(o, "@odata.nextLink");
            if (more) next = g_strdup(more);
            json_node_unref(view);
        }
        g_free(next);
        if (!events) break;
    }
    g_free(a);
    g_free(b);
    json_node_unref(root);
    return events;
}
