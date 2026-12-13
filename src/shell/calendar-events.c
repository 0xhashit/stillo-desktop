/* Events for the notification center's calendar, read from stillo-calendar (src/calendar) over
 * org.stillo.Calendar1. That service is optional: without it the calendar simply shows no events.
 * Asking for events also starts it through D-Bus activation, so its reminders run from login on. */
#include "shell.h"

#define SERVICE "org.stillo.Calendar"
#define OBJECT "/org/stillo/Calendar"
#define API "org.stillo.Calendar1"

static GDBusConnection *bus;
static GPtrArray *events;           /* FgCalendarEvent, of the last range asked for */
static gint64 range_from, range_to;
static guint generation;
static void (*on_change)(void);

static void event_free(gpointer data) {
    FgCalendarEvent *e = data;
    g_free(e->title); g_free(e->location); g_free(e->calendar); g_free(e->color);
    g_free(e);
}

static int by_start(gconstpointer a, gconstpointer b) {
    const FgCalendarEvent *x = *(FgCalendarEvent *const *)a, *y = *(FgCalendarEvent *const *)b;
    if (x->all_day != y->all_day) return x->all_day ? -1 : 1;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return g_utf8_collate(x->title, y->title);
}

static void events_ready(GObject *source, GAsyncResult *result, gpointer data) {
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (GPOINTER_TO_UINT(data) != generation) {
        if (reply) g_variant_unref(reply);
        return;
    }
    g_ptr_array_set_size(events, 0);
    if (reply) {
        GVariant *list = g_variant_get_child_value(reply, 0);
        GVariantIter iter;
        const char *uid, *title, *location, *calendar, *color;
        gint64 start, end;
        gboolean all_day;
        g_variant_iter_init(&iter, list);
        while (g_variant_iter_next(&iter, "(&s&s&sxxb&s&s)", &uid, &title, &location, &start, &end, &all_day,
                                   &calendar, &color)) {
            FgCalendarEvent *e = g_new0(FgCalendarEvent, 1);
            e->title = g_strdup(title);
            e->location = g_strdup(location);
            e->calendar = g_strdup(calendar);
            e->color = g_strdup(color);
            e->start = start;
            e->end = end;
            e->all_day = all_day;
            g_ptr_array_add(events, e);
        }
        g_variant_unref(list);
        g_variant_unref(reply);
        g_ptr_array_sort(events, by_start);
    }
    if (on_change) on_change();
}

static void fetch(GDBusCallFlags flags) {
    if (!bus) return;
    generation++;
    g_dbus_connection_call(bus, SERVICE, OBJECT, API, "GetEvents", g_variant_new("(xx)", range_from, range_to),
                           G_VARIANT_TYPE("(a(sssxxbss))"), flags, 5000, NULL, events_ready,
                           GUINT_TO_POINTER(generation));
}

static void service_changed(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                            const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal; (void)parameters; (void)data;
    if (range_to > range_from) fetch(G_DBUS_CALL_FLAGS_NO_AUTO_START);
}

void fg_calendar_events_init(void (*changed)(void)) {
    on_change = changed;
    if (bus) return;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    events = g_ptr_array_new_with_free_func(event_free);
    g_dbus_connection_signal_subscribe(bus, SERVICE, API, "Changed", OBJECT, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                       service_changed, NULL, NULL);
    /* Start the service with the session (for reminders), reading this month meanwhile. */
    GDateTime *now = g_date_time_new_now_local();
    GDateTime *first = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now), 1, 0, 0, 0);
    GDateTime *later = g_date_time_add_months(first, 1);
    range_from = g_date_time_to_unix(first);
    range_to = g_date_time_to_unix(later);
    g_date_time_unref(later);
    g_date_time_unref(first);
    g_date_time_unref(now);
    fetch(G_DBUS_CALL_FLAGS_NONE);
}

void fg_calendar_events_show(gint64 from, gint64 to) {
    if (from == range_from && to == range_to && events) return;
    range_from = from;
    range_to = to;
    if (events) g_ptr_array_set_size(events, 0);
    fetch(G_DBUS_CALL_FLAGS_NONE);
}

GPtrArray *fg_calendar_events_between(gint64 from, gint64 to) {
    GPtrArray *found = g_ptr_array_new();
    for (guint i = 0; events && i < events->len; i++) {
        FgCalendarEvent *e = g_ptr_array_index(events, i);
        if ((e->end > from && e->start < to) || (e->start == e->end && e->start >= from && e->start < to))
            g_ptr_array_add(found, e);
    }
    return found;
}
