/* stillo-calendar: reads calendars of the online accounts (GNOME Online Accounts) and serves their events to
 * the shell and Settings over org.stillo.Calendar1; also pops up event reminders.
 *
 * Sign-in and tokens stay with GNOME Online Accounts, which keeps them in the keyring (libsecret). This program
 * asks it for a short-lived access token before each sync, sends it to the account's own server and forgets
 * it. Tokens and passwords are never written to disk or logged.
 *
 * Lab hook: STILLO_CALENDAR_ACCOUNTS=<keyfile> replaces GNOME Online Accounts with fixed accounts (groups with
 * kind=google|ms_graph|caldav, name, identity, url, auth), for tests against local fake servers. */
#include "calendar.h"

#define GOA_API_IS_SUBJECT_TO_CHANGE
#include <goa/goa.h>
#include <glib/gstdio.h>
#include <string.h>

#define BUS_NAME "org.stillo.Calendar"
#define OBJECT_PATH "/org/stillo/Calendar"
#define API "org.stillo.Calendar1"
#define GOOGLE_CALDAV "https://apidata.googleusercontent.com/caldav/v2/"
#define GRAPH "https://graph.microsoft.com/v1.0"
#define SYNC_MINUTES 15

static const char introspection[] =
    "<node><interface name='" API "'>"
    "<method name='GetEvents'><arg direction='in' type='x' name='from'/><arg direction='in' type='x' name='to'/>"
    "<arg direction='out' type='a(sssxxbss)' name='events'/></method>"
    "<method name='GetAccounts'><arg direction='out' type='a(ssssbbbs)' name='accounts'/></method>"
    "<method name='AddAccount'><arg direction='in' type='s' name='provider'/></method>"
    "<method name='SignInAgain'><arg direction='in' type='s' name='id'/></method>"
    "<method name='RemoveAccount'><arg direction='in' type='s' name='id'/></method>"
    "<method name='SetCalendarEnabled'><arg direction='in' type='s' name='id'/><arg direction='in' type='b' name='enabled'/></method>"
    "<method name='Refresh'/>"
    "<method name='GetProviders'><arg direction='out' type='as' name='providers'/></method>"
    "<signal name='Changed'/><signal name='AccountsChanged'/>"
    "</interface></node>";

typedef struct {
    char *id, *kind, *name, *identity;   /* kind: google, ms_graph (Microsoft 365), caldav or another GOA provider type */
    char *url, *fixed_auth;              /* lab accounts only */
    GoaObject *goa;
    gboolean calendar, enabled, attention;
    GPtrArray *events;                   /* StEvent */
    char *status;
    gboolean syncing, again;
} Account;

static GDBusConnection *bus;
static GoaClient *goa_client;
static GHashTable *accounts;             /* id -> Account */
static gint64 window_from, window_to;
static GSettings *desktop;
static GHashTable *reminded;             /* "uid" of occurrences already announced */
static guint changed_source;
static gint64 last_reminder_check;

static void sync_all(void);

/* ---- Accounts ---- */

static void account_free(gpointer data) {
    Account *a = data;
    g_free(a->id); g_free(a->kind); g_free(a->name); g_free(a->identity); g_free(a->url); g_free(a->status);
    if (a->fixed_auth) memset(a->fixed_auth, 0, strlen(a->fixed_auth));
    g_free(a->fixed_auth);
    if (a->goa) g_object_unref(a->goa);
    if (a->events) g_ptr_array_unref(a->events);
    g_free(a);
}

static gboolean emit_changed(gpointer data) {
    (void)data;
    changed_source = 0;
    if (bus) g_dbus_connection_emit_signal(bus, NULL, OBJECT_PATH, API, "Changed", NULL, NULL);
    return G_SOURCE_REMOVE;
}

static void changed_later(void) {
    if (!changed_source) changed_source = g_timeout_add(150, emit_changed, NULL);
}

static void accounts_changed(void) {
    if (bus) g_dbus_connection_emit_signal(bus, NULL, OBJECT_PATH, API, "AccountsChanged", NULL, NULL);
    changed_later();
}

static gboolean calendar_capable(const char *kind, GoaObject *object) {
    return g_str_equal(kind, "google") || g_str_equal(kind, "ms_graph") || (object && goa_object_peek_calendar(object));
}

static Account *account_from_goa(GoaObject *object) {
    GoaAccount *ga = goa_object_peek_account(object);
    if (!ga) return NULL;
    Account *a = g_new0(Account, 1);
    a->id = g_strdup(goa_account_get_id(ga));
    a->kind = g_strdup(goa_account_get_provider_type(ga));
    a->name = g_strdup(goa_account_get_provider_name(ga));
    a->identity = g_strdup(goa_account_get_presentation_identity(ga));
    a->goa = g_object_ref(object);
    a->calendar = calendar_capable(a->kind, object);
    a->enabled = a->calendar && !goa_account_get_calendar_disabled(ga);
    a->attention = goa_account_get_attention_needed(ga);
    return a;
}

static void keep_events(Account *fresh) {
    Account *old = g_hash_table_lookup(accounts, fresh->id);
    if (!old) return;
    fresh->events = old->events ? g_ptr_array_ref(old->events) : NULL;
    fresh->status = g_strdup(old->status);
    fresh->syncing = old->syncing;
    fresh->again = old->again;
}

static void load_lab_accounts(const char *path) {
    GKeyFile *file = g_key_file_new();
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL)) {
        g_warning("stillo-calendar: cannot read %s", path);
        g_key_file_free(file);
        return;
    }
    char **groups = g_key_file_get_groups(file, NULL);
    for (char **g = groups; *g; g++) {
        Account *a = g_new0(Account, 1);
        a->id = g_strdup(*g);
        a->kind = g_key_file_get_string(file, *g, "kind", NULL);
        if (!a->kind) a->kind = g_strdup("caldav");
        a->name = g_key_file_get_string(file, *g, "name", NULL);
        a->identity = g_key_file_get_string(file, *g, "identity", NULL);
        a->url = g_key_file_get_string(file, *g, "url", NULL);
        a->fixed_auth = g_key_file_get_string(file, *g, "auth", NULL);
        a->calendar = TRUE;
        a->enabled = !g_key_file_get_boolean(file, *g, "disabled", NULL);
        if (!a->name) a->name = g_strdup(a->kind);
        if (!a->identity) a->identity = g_strdup(*g);
        g_hash_table_replace(accounts, a->id, a);
    }
    g_strfreev(groups);
    g_key_file_free(file);
}

static void reload_goa(void) {
    if (!goa_client) return;
    GHashTable *fresh = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, account_free);
    GList *list = goa_client_get_accounts(goa_client);
    for (GList *l = list; l; l = l->next) {
        Account *a = account_from_goa(l->data);
        if (!a) continue;
        keep_events(a);
        g_hash_table_replace(fresh, a->id, a);
    }
    g_list_free_full(list, g_object_unref);
    g_hash_table_destroy(accounts);
    accounts = fresh;
}

static void goa_changed(GoaClient *client, GoaObject *object, gpointer data) {
    (void)client; (void)object; (void)data;
    reload_goa();
    accounts_changed();
    sync_all();
}

/* ---- Syncing ---- */

typedef struct {
    char *id, *kind, *url, *fallback, *fixed_auth, *identity;
    GoaObject *goa;
    gint64 from, to;
    GPtrArray *events;
    GError *error;
} Job;

static void job_free(Job *job) {
    g_free(job->id); g_free(job->kind); g_free(job->url); g_free(job->fallback); g_free(job->identity);
    if (job->fixed_auth) memset(job->fixed_auth, 0, strlen(job->fixed_auth));
    g_free(job->fixed_auth);
    if (job->goa) g_object_unref(job->goa);
    if (job->events) g_ptr_array_unref(job->events);
    g_clear_error(&job->error);
    g_free(job);
}

static void wipe(char *secret) {
    if (secret) memset(secret, 0, strlen(secret));
    g_free(secret);
}

/* The Authorization value for this attempt, straight from GNOME Online Accounts. */
static char *credentials(Job *job, gboolean renew, GError **error) {
    if (job->fixed_auth) return g_strdup(job->fixed_auth);
    GoaAccount *account = goa_object_peek_account(job->goa);
    if (renew && account && !goa_account_call_ensure_credentials_sync(account, NULL, NULL, error)) return NULL;
    GoaOAuth2Based *oauth2 = goa_object_peek_oauth2_based(job->goa);
    if (oauth2) {
        char *token = NULL;
        if (!goa_oauth2_based_call_get_access_token_sync(oauth2, &token, NULL, NULL, error)) return NULL;
        char *value = g_strconcat("Bearer ", token, NULL);
        wipe(token);
        return value;
    }
    GoaPasswordBased *password_based = goa_object_peek_password_based(job->goa);
    if (password_based) {
        char *password = NULL;
        if (!goa_password_based_call_get_password_sync(password_based, "", &password, NULL, error)) return NULL;
        char *user = goa_account_dup_identity(account);
        char *pair = g_strconcat(user ? user : "", ":", password, NULL);
        char *encoded = g_base64_encode((const guchar *)pair, strlen(pair));
        char *value = g_strconcat("Basic ", encoded, NULL);
        wipe(password); wipe(pair); wipe(encoded);
        g_free(user);
        return value;
    }
    g_set_error(error, ST_ERROR, ST_ERROR_AUTH, "This account has no sign-in Stillo can use for calendars");
    return NULL;
}

static void sync_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable) {
    (void)source; (void)cancellable;
    Job *job = data;
    SoupSession *session = soup_session_new_with_options("user-agent", "Stillo-Calendar/1.0", "timeout", 40, NULL);
    for (int attempt = 0; attempt < 2; attempt++) {
        g_clear_error(&job->error);
        char *auth = credentials(job, attempt > 0, &job->error);
        if (!auth) break;
        if (g_str_equal(job->kind, "ms_graph"))
            job->events = st_fetch_graph(session, job->url, auth, job->from, job->to, &job->error);
        else
            job->events = st_fetch_caldav(session, job->url, job->fallback, auth, job->from, job->to, &job->error);
        wipe(auth);
        if (job->events || !g_error_matches(job->error, ST_ERROR, ST_ERROR_AUTH) || job->fixed_auth) break;
    }
    g_object_unref(session);
    g_task_return_boolean(task, TRUE);
}

static void sync_account(Account *a);

static void sync_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    Job *job = g_task_get_task_data(G_TASK(result));
    Account *a = g_hash_table_lookup(accounts, job->id);
    if (!a) return;
    a->syncing = FALSE;
    g_free(a->status);
    if (job->events) {
        if (a->events) g_ptr_array_unref(a->events);
        a->events = g_ptr_array_ref(job->events);
        a->status = g_strdup_printf("%u", job->events->len);
    } else {
        /* Keep the last events: a lost network should not empty the calendar. */
        g_dbus_error_strip_remote_error(job->error);
        a->status = g_strdup_printf("!%s", job->error ? job->error->message : "Could not read the calendar");
        g_message("stillo-calendar: %s (%s): %s", a->identity, a->kind, a->status + 1);
    }
    accounts_changed();
    if (a->again) {
        a->again = FALSE;
        sync_account(a);
    }
}

static void sync_account(Account *a) {
    if (!a->calendar || !a->enabled) return;
    if (a->syncing) {
        a->again = TRUE;
        return;
    }
    Job *job = g_new0(Job, 1);
    job->id = g_strdup(a->id);
    job->kind = g_strdup(a->kind);
    job->identity = g_strdup(a->identity);
    job->fixed_auth = g_strdup(a->fixed_auth);
    job->goa = a->goa ? g_object_ref(a->goa) : NULL;
    job->from = window_from;
    job->to = window_to;
    if (a->url) {
        job->url = g_strdup(a->url);
    } else if (g_str_equal(a->kind, "ms_graph")) {
        job->url = g_strdup(GRAPH);
    } else if (g_str_equal(a->kind, "google")) {
        /* GNOME Online Accounts gives Google's CalDAV principal (…/caldav/v2/<email>/user), which lists every
         * calendar; "<email>/events" is the main calendar, read directly when the listing gives nothing. */
        GoaCalendar *cal = a->goa ? goa_object_peek_calendar(a->goa) : NULL;
        const char *uri = cal ? goa_calendar_get_uri(cal) : NULL;
        char *escaped = g_uri_escape_string(a->identity, "@", FALSE);
        job->url = uri && *uri ? g_strdup(uri) : g_strdup_printf("%s%s/user", GOOGLE_CALDAV, escaped);
        job->fallback = g_strdup_printf("%s%s/events", GOOGLE_CALDAV, escaped);
        g_free(escaped);
    } else {
        GoaCalendar *cal = a->goa ? goa_object_peek_calendar(a->goa) : NULL;
        if (!cal || !goa_calendar_get_uri(cal)) {
            job_free(job);
            return;
        }
        job->url = g_strdup(goa_calendar_get_uri(cal));
    }
    a->syncing = TRUE;
    GTask *task = g_task_new(NULL, NULL, sync_done, NULL);
    g_task_set_task_data(task, job, (GDestroyNotify)job_free);
    g_task_run_in_thread(task, sync_thread);
    g_object_unref(task);
}

static void sync_all(void) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, accounts);
    while (g_hash_table_iter_next(&iter, NULL, &value)) sync_account(value);
}

static gboolean periodic_sync(gpointer data) {
    (void)data;
    sync_all();
    return G_SOURCE_CONTINUE;
}

static gint64 day_start(int days_from_today) {
    GDateTime *now = g_date_time_new_now_local();
    GDateTime *midnight = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
                                                g_date_time_get_day_of_month(now), 0, 0, 0);
    GDateTime *moved = g_date_time_add_days(midnight, days_from_today);
    gint64 t = g_date_time_to_unix(moved);
    g_date_time_unref(moved);
    g_date_time_unref(midnight);
    g_date_time_unref(now);
    return t;
}

/* The shell asked for a month outside what is synced: widen the window and sync again. */
static void cover(gint64 from, gint64 to) {
    gboolean wider = FALSE;
    if (from < window_from) { window_from = from - 31 * 86400; wider = TRUE; }
    if (to > window_to) { window_to = to + 31 * 86400; wider = TRUE; }
    if (wider) sync_all();
}

/* ---- Reminders ---- */

static char *state_file(void) {
    return g_build_filename(g_get_user_state_dir(), "stillo", "calendar-reminded", NULL);
}

static void load_reminded(void) {
    reminded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char *path = state_file(), *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        char **lines = g_strsplit(text, "\n", -1);
        for (char **l = lines; *l; l++)
            if (**l) g_hash_table_add(reminded, g_strdup(*l));
        g_strfreev(lines);
    }
    g_free(text);
    g_free(path);
}

/* Keys end in "@<start>"; ones for events long past are dropped. */
static void save_reminded(void) {
    GString *out = g_string_new(NULL);
    gint64 cutoff = g_get_real_time() / G_USEC_PER_SEC - 2 * 86400;
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, reminded);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        const char *at = strrchr(key, '@');
        if (at && g_ascii_strtoll(at + 1, NULL, 10) < cutoff) {
            g_hash_table_iter_remove(&iter);
            continue;
        }
        g_string_append_printf(out, "%s\n", (const char *)key);
    }
    char *path = state_file(), *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_file_set_contents_full(path, out->str, (gssize)out->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
    g_free(dir);
    g_free(path);
    g_string_free(out, TRUE);
}

static int lead_minutes(void) {
    if (!desktop) return 10;
    return g_settings_get_int(desktop, "calendar-reminder-minutes");
}

static char *clock_text(gint64 t) {
    GDateTime *d = g_date_time_new_from_unix_local(t);
    char *s = g_date_time_format(d, "%H:%M");
    g_date_time_unref(d);
    return s;
}

static void notify(StEvent *e, gint64 now) {
    char *from = clock_text(e->start), *to = clock_text(e->end);
    gint64 minutes = (e->start - now + 30) / 60;
    char *soon = minutes <= 0 ? g_strdup("Now") : minutes < 60 ? g_strdup_printf("In %" G_GINT64_FORMAT " min", minutes)
               : minutes % 60 ? g_strdup_printf("In %" G_GINT64_FORMAT " h %" G_GINT64_FORMAT " min", minutes / 60, minutes % 60)
               : g_strdup_printf("In %" G_GINT64_FORMAT " h", minutes / 60);
    char *body = *e->location ? g_strdup_printf("%s · %s–%s · %s", soon, from, to, e->location)
                              : g_strdup_printf("%s · %s–%s", soon, from, to);
    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("x-stillo.calendar"));
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(1));
    g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", "Notify",
        g_variant_new("(susssasa{sv}i)", "Calendar", 0, "x-office-calendar", e->title, body, NULL, &hints, -1),
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
    g_free(soon); g_free(body); g_free(from); g_free(to);
}

static gboolean check_reminders(gpointer data) {
    (void)data;
    int lead = lead_minutes();
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    gboolean any = FALSE;
    if (lead >= 0 && bus) {
        GHashTableIter iter;
        gpointer value;
        g_hash_table_iter_init(&iter, accounts);
        while (g_hash_table_iter_next(&iter, NULL, &value)) {
            Account *a = value;
            if (!a->enabled || !a->events) continue;
            for (guint i = 0; i < a->events->len; i++) {
                StEvent *e = g_ptr_array_index(a->events, i);
                if (e->all_day) continue;
                gint64 due = e->start - (gint64)lead * 60;
                /* Remind once between the reminder time and the start (a minute's grace for "at start"),
                 * also when Stillo starts late; never for events already under way. */
                if (now < due || now >= e->start + (lead == 0 ? 60 : 0)) continue;
                char *key = g_strdup_printf("%s|%s@%" G_GINT64_FORMAT, a->id, e->uid, e->start);
                if (g_hash_table_contains(reminded, key)) {
                    g_free(key);
                    continue;
                }
                g_hash_table_add(reminded, key);
                notify(e, now);
                any = TRUE;
            }
        }
    }
    if (any || now - last_reminder_check > 6 * 3600) {
        save_reminded();
        last_reminder_check = now;
    }
    return G_SOURCE_CONTINUE;
}

/* ---- D-Bus ---- */

static void spawn_helper(const char *verb, const char *arg, GError **error) {
    const char *helper = g_getenv("STILLO_ONLINE_ACCOUNTS_HELPER");
    char *path = helper ? g_strdup(helper) : g_build_filename(STILLO_LIBEXEC, "stillo-online-accounts", NULL);
    const char *argv[] = {path, verb, arg, NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, error);
    g_free(path);
}

static GVariant *events_between(gint64 from, gint64 to) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(sssxxbss)"));
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, accounts);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Account *a = value;
        if (!a->enabled || !a->events) continue;
        for (guint i = 0; i < a->events->len; i++) {
            StEvent *e = g_ptr_array_index(a->events, i);
            gboolean overlaps = e->end > from && e->start < to;
            if (!overlaps && !(e->start == e->end && e->start >= from && e->start < to)) continue;
            g_variant_builder_add(&b, "(sssxxbss)", e->uid, e->title, e->location, e->start, e->end, e->all_day,
                                  e->calendar, e->color);
        }
    }
    return g_variant_builder_end(&b);
}

static GVariant *account_list(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(ssssbbbs)"));
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, accounts);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Account *a = value;
        const char *status = a->syncing && !a->status ? "…" : a->status ? a->status : "";
        g_variant_builder_add(&b, "(ssssbbbs)", a->id, a->kind, a->name ? a->name : a->kind,
                              a->identity ? a->identity : "", a->calendar, a->enabled, a->attention, status);
    }
    return g_variant_builder_end(&b);
}

static GVariant *provider_list(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    if (goa_client) {
        /* Providers this GNOME Online Accounts build offers and the system has not turned off. */
        GKeyFile *conf = g_key_file_new();
        g_key_file_load_from_file(conf, "/etc/goa.conf", G_KEY_FILE_NONE, NULL);
        for (const char *const *p = (const char *const[]){"google", "ms_graph", NULL}; *p; p++) {
            GError *error = NULL;
            gboolean on = g_key_file_get_boolean(conf, *p, "Provider", &error);
            if (error || on) g_variant_builder_add(&b, "s", *p);
            g_clear_error(&error);
        }
        g_key_file_free(conf);
    }
    return g_variant_builder_end(&b);
}

static Account *find(const char *id, GDBusMethodInvocation *invocation) {
    Account *a = g_hash_table_lookup(accounts, id);
    if (!a) g_dbus_method_invocation_return_dbus_error(invocation, "org.stillo.Calendar.Error.NoAccount",
                                                       "That account is gone");
    return a;
}

static void removed(GObject *source, GAsyncResult *result, gpointer data) {
    GDBusMethodInvocation *invocation = data;
    GError *error = NULL;
    if (goa_account_call_remove_finish(GOA_ACCOUNT(source), result, &error)) {
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else {
        g_dbus_error_strip_remote_error(error);
        g_dbus_method_invocation_return_dbus_error(invocation, "org.stillo.Calendar.Error.Failed", error->message);
        g_error_free(error);
    }
}

static void method(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                   const char *name, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)data;
    GError *error = NULL;
    if (g_str_equal(name, "GetEvents")) {
        gint64 from, to;
        g_variant_get(params, "(xx)", &from, &to);
        cover(from, to);
        g_dbus_method_invocation_return_value(invocation, g_variant_new_tuple((GVariant *[]){events_between(from, to)}, 1));
    } else if (g_str_equal(name, "GetAccounts")) {
        g_dbus_method_invocation_return_value(invocation, g_variant_new_tuple((GVariant *[]){account_list()}, 1));
    } else if (g_str_equal(name, "GetProviders")) {
        g_dbus_method_invocation_return_value(invocation, g_variant_new_tuple((GVariant *[]){provider_list()}, 1));
    } else if (g_str_equal(name, "AddAccount")) {
        const char *provider;
        g_variant_get(params, "(&s)", &provider);
        if (!g_str_equal(provider, "google") && !g_str_equal(provider, "ms_graph")) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.stillo.Calendar.Error.Failed", "Unknown provider");
            return;
        }
        spawn_helper("add", provider, &error);
        if (error) {
            g_dbus_method_invocation_return_gerror(invocation, error);
            g_error_free(error);
        } else g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (g_str_equal(name, "SignInAgain")) {
        const char *id;
        g_variant_get(params, "(&s)", &id);
        if (!find(id, invocation)) return;
        spawn_helper("refresh", id, &error);
        if (error) {
            g_dbus_method_invocation_return_gerror(invocation, error);
            g_error_free(error);
        } else g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (g_str_equal(name, "RemoveAccount")) {
        const char *id;
        g_variant_get(params, "(&s)", &id);
        Account *a = find(id, invocation);
        if (!a) return;
        if (!a->goa) {
            g_hash_table_remove(accounts, id);
            accounts_changed();
            g_dbus_method_invocation_return_value(invocation, NULL);
            return;
        }
        goa_account_call_remove(goa_object_peek_account(a->goa), NULL, removed, invocation);
    } else if (g_str_equal(name, "SetCalendarEnabled")) {
        const char *id;
        gboolean enabled;
        g_variant_get(params, "(&sb)", &id, &enabled);
        Account *a = find(id, invocation);
        if (!a) return;
        if (a->goa) goa_account_set_calendar_disabled(goa_object_peek_account(a->goa), !enabled);
        a->enabled = a->calendar && enabled;
        if (a->enabled) sync_account(a);
        accounts_changed();
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (g_str_equal(name, "Refresh")) {
        sync_all();
        g_dbus_method_invocation_return_value(invocation, NULL);
    }
}

static void bus_acquired(GDBusConnection *connection, const char *name, gpointer data) {
    (void)name; (void)data;
    bus = connection;
    static const GDBusInterfaceVTable vtable = {method, NULL, NULL, {0}};
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(introspection, NULL);
    g_dbus_connection_register_object(connection, OBJECT_PATH, info->interfaces[0], &vtable, NULL, NULL, NULL);
    g_dbus_node_info_unref(info);
}

static void name_lost(GDBusConnection *connection, const char *name, gpointer data) {
    (void)connection; (void)data;
    g_message("stillo-calendar: %s is taken, exiting", name);
    exit(0);
}

/* Sync after the computer wakes, when the events are most likely stale. */
static void sleep_signal(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                         const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal; (void)data;
    gboolean going;
    g_variant_get(params, "(b)", &going);
    if (!going) sync_all();
}

int main(void) {
    accounts = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, account_free);
    window_from = day_start(-45);
    window_to = day_start(120);
    GSettingsSchema *schema = g_settings_schema_source_get_default()
        ? g_settings_schema_source_lookup(g_settings_schema_source_get_default(), "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "calendar-reminder-minutes"))
        desktop = g_settings_new("org.stillo.desktop");
    if (schema) g_settings_schema_unref(schema);
    load_reminded();

    const char *lab = g_getenv("STILLO_CALENDAR_ACCOUNTS");
    if (lab && *lab) {
        load_lab_accounts(lab);
    } else {
        GError *error = NULL;
        goa_client = goa_client_new_sync(NULL, &error);
        if (!goa_client) {
            g_message("stillo-calendar: GNOME Online Accounts is not available: %s", error->message);
            g_error_free(error);
        } else {
            reload_goa();
            g_signal_connect(goa_client, "account-added", G_CALLBACK(goa_changed), NULL);
            g_signal_connect(goa_client, "account-removed", G_CALLBACK(goa_changed), NULL);
            g_signal_connect(goa_client, "account-changed", G_CALLBACK(goa_changed), NULL);
        }
    }
    g_bus_own_name(G_BUS_TYPE_SESSION, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE, bus_acquired, NULL, name_lost, NULL, NULL);
    GDBusConnection *system = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (system && !g_getenv("STILLO_CALENDAR_ACCOUNTS"))
        g_dbus_connection_signal_subscribe(system, "org.freedesktop.login1", "org.freedesktop.login1.Manager",
                                           "PrepareForSleep", "/org/freedesktop/login1", NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, sleep_signal, NULL, NULL);
    sync_all();
    g_timeout_add_seconds(SYNC_MINUTES * 60, periodic_sync, NULL);
    g_timeout_add_seconds(20, check_reminders, NULL);
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    return 0;
}
