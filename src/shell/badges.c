/* Unread counts and progress for dock icons, from the launcher API that Discord, Telegram, Element, Slack
 * and other apps already speak: the signal com.canonical.Unity.LauncherEntry.Update(s app_uri, a{sv})
 * with "count" (x), "count-visible" (b), "progress" (d), "progress-visible" (b) and "urgent" (b).
 * app_uri is "application://<desktop id>". Each sender keeps its own values, so several instances of
 * one app (such as app profiles) add up, and a sender's values go away when it leaves the bus. */
#include "shell.h"
#include <string.h>

typedef struct {
    gint64 count;
    double progress;
    gboolean count_visible, progress_visible, urgent;
} Entry;

static GDBusConnection *bus;
static GHashTable *apps;     /* normalized desktop id -> (sender -> Entry) */
static GSList *watchers;     /* (callback, data) pairs, stored as consecutive nodes */
static guint notify_source;
static GHashTable *seen;     /* casefolded app name -> monotonic time its window was last focused */

/* "application://org.telegram.desktop.desktop" -> "org.telegram.desktop". A window's app id has no
 * ".desktop" file suffix to drop, even when it ends in ".desktop" itself. */
static char *normalize(const char *id, gboolean desktop_file) {
    if (!id) return NULL;
    if (g_str_has_prefix(id, "application://")) id += strlen("application://");
    char *base = g_ascii_strdown(id, -1);
    if (desktop_file && g_str_has_suffix(base, ".desktop")) base[strlen(base) - strlen(".desktop")] = '\0';
    return base;
}

/* The last part of a reverse-DNS id ("com.discordapp.Discord" -> "discord"), when it names the app. */
static const char *short_name(const char *base) {
    const char *dot = strrchr(base, '.');
    const char *name = dot ? dot + 1 : base;
    return *name && strcmp(name, "desktop") != 0 ? name : NULL;
}

static gboolean notify_now(gpointer data) {
    (void)data;
    notify_source = 0;
    for (GSList *l = watchers; l && l->next; l = l->next->next) ((void (*)(gpointer))l->data)(l->next->data);
    return G_SOURCE_REMOVE;
}

static void notify(void) {
    /* Apps may send several updates at once; redraw the dock once. */
    if (!notify_source) notify_source = g_idle_add(notify_now, NULL);
}

static void update(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                   const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)path; (void)iface; (void)signal; (void)data;
    if (!sender || !g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv})"))) return;
    const char *uri;
    GVariant *props;
    g_variant_get(params, "(&s@a{sv})", &uri, &props);
    g_autofree char *key = normalize(uri, TRUE);
    if (key && *key) {
        GHashTable *senders = g_hash_table_lookup(apps, key);
        if (!senders) {
            senders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
            g_hash_table_insert(apps, g_strdup(key), senders);
        }
        Entry *e = g_hash_table_lookup(senders, sender);
        if (!e) {
            e = g_new0(Entry, 1);
            g_hash_table_insert(senders, g_strdup(sender), e);
        }
        /* Each update carries only the properties that changed. */
        g_variant_lookup(props, "count", "x", &e->count);
        g_variant_lookup(props, "count-visible", "b", &e->count_visible);
        g_variant_lookup(props, "progress", "d", &e->progress);
        g_variant_lookup(props, "progress-visible", "b", &e->progress_visible);
        g_variant_lookup(props, "urgent", "b", &e->urgent);
        notify();
    }
    g_variant_unref(props);
}

static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (*new_owner || *name != ':') return;
    gboolean gone = FALSE;
    GHashTableIter it;
    gpointer senders;
    g_hash_table_iter_init(&it, apps);
    while (g_hash_table_iter_next(&it, NULL, &senders)) gone |= g_hash_table_remove(senders, name);
    if (gone) notify();
}

static void unseen_changed(gpointer data) {
    (void)data;
    notify();
}

void fg_badges_init(void) {
    if (apps) return;
    apps = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    g_dbus_connection_signal_subscribe(bus, NULL, "com.canonical.Unity.LauncherEntry", "Update", NULL, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, update, NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
                                       "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed,
                                       NULL, NULL);
    fg_notification_watch_unseen(unseen_changed, NULL);
}

void fg_badges_watch(void (*callback)(gpointer), gpointer data) {
    watchers = g_slist_append(watchers, (gpointer)callback);
    watchers = g_slist_append(watchers, data);
}

void fg_badges_unwatch(gpointer data) {
    for (GSList *l = watchers; l && l->next; l = l->next->next)
        if (l->next->data == data) {
            GSList *callback = l, *value = l->next;
            watchers = g_slist_delete_link(g_slist_delete_link(watchers, value), callback);
            return;
        }
}

static GHashTable *senders_for(const char *base) {
    GHashTable *senders = g_hash_table_lookup(apps, base);
    if (senders) return senders;
    const char *name = short_name(base);
    if (!name) return NULL;
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, apps);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        const char *other = short_name(key);
        if (other && strcmp(other, name) == 0) return value;
    }
    return NULL;
}

/* The badge for a dock icon: app is its desktop entry (or NULL), window_id the window's app id otherwise. */
FgBadge fg_badge_for(GAppInfo *app, const char *window_id) {
    FgBadge badge = {0};
    if (!apps) return badge;
    g_autofree char *base = app ? normalize(g_app_info_get_id(app), TRUE) : normalize(window_id, FALSE);
    GHashTable *senders = base ? senders_for(base) : NULL;
    gboolean reported = FALSE;
    if (senders) {
        GHashTableIter it;
        gpointer value;
        double progress = 0;
        int with_progress = 0;
        g_hash_table_iter_init(&it, senders);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            Entry *e = value;
            reported = TRUE;
            if (e->count_visible && e->count > 0) badge.count += e->count;
            if (e->progress_visible) { progress += CLAMP(e->progress, 0, 1); with_progress++; }
            badge.urgent |= e->urgent;
        }
        if (with_progress) { badge.progress = progress / with_progress; badge.show_progress = TRUE; }
    }
    /* Apps that do not report counts still get their unseen notifications counted, but only those that
     * arrived after the app's window was last in front: looking at the app counts as having seen them. */
    if (!reported && app) {
        const char *names[] = {g_app_info_get_display_name(app), g_app_info_get_name(app)};
        for (gsize i = 0; i < G_N_ELEMENTS(names) && !badge.count; i++) {
            g_autofree char *key = names[i] ? g_utf8_casefold(names[i], -1) : NULL;
            gint64 since = key && seen ? GPOINTER_TO_SIZE(g_hash_table_lookup(seen, key)) : 0;
            badge.count = fg_notification_unseen_for(names[i], since);
        }
    }
    return badge;
}

/* The app's window is in front: its notifications so far no longer count on its icon. */
void fg_badge_seen(GAppInfo *app) {
    if (!app) return;
    if (!seen) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const char *names[] = {g_app_info_get_display_name(app), g_app_info_get_name(app)};
    gint64 now = g_get_monotonic_time();
    for (gsize i = 0; i < G_N_ELEMENTS(names); i++)
        if (names[i]) g_hash_table_insert(seen, g_utf8_casefold(names[i], -1), GSIZE_TO_POINTER((gsize)now));
    notify();
}
