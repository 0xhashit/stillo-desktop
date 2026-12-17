/* Notification center: the top bar's clock opens a column of floating cards with a month calendar,
 * Do Not Disturb and past notifications stacked by app. The history is dunst's own (the store Settings >
 * Notifications shows), read and changed over its org.dunstproject.cmd0 interface, so there is one store.
 *
 * Wayland: an overlay layer surface fills the free area of the clock's output, so a click outside the cards
 * closes it and the bar and dock keep their space. Xorg: an override-redirect popup under the clock with a
 * pointer and keyboard grab. Without an X11 compositor the cards sit on one solid, shaped panel. */
#include "panel-motion.h"
#include "shell.h"
#include "tasks.h"
#include "notification-apps.h"

#include <gdk/gdkx.h>
#include <gtk-layer-shell.h>
#include <langinfo.h>

#define DUNST "org.freedesktop.Notifications"
#define DUNST_PATH "/org/freedesktop/Notifications"
#define DUNST_CMD "org.dunstproject.cmd0"
#define WIDTH 400          /* default width; Settings > Notifications or dragging a side edge changes it */
#define MIN_WIDTH 340
#define MAX_WIDTH 720
#define GRIP 8             /* how close to a side edge a press starts a resize */
#define SHADOW 22 /* room around the cards for their shadow */
#define BAR_HEIGHT 36

typedef struct {
    guint id;
    gint64 stamp; /* dunst's monotonic microseconds */
    char *app, *summary, *body, *icon;
    char *sender; /* the app name as sent, before "Other" and "Phone" */
    char *entry; /* the sender's desktop-entry hint, when dunst kept it */
    gboolean critical;
} Note;

typedef struct {
    char *app;
    GPtrArray *notes; /* newest first */
} Group;

static GDBusConnection *bus;
static GPtrArray *indicators;      /* one clock button per output */
static GPtrArray *notes;           /* the last history read, newest first */
static gboolean paused, have_service;
static gint64 seen_until;          /* notifications up to here count as seen */
static guint refresh_source;
static GHashTable *expanded;       /* apps whose stack is open */
static GHashTable *app_icons;      /* app name -> GIcon or NULL */

/* The open panel. */
static GtkWidget *window, *holder, *face, *list_box, *count_label, *clear_button, *dnd_switch, *scroll;
static GtkWidget *month_title, *day_grid, *weekday_title, *date_title, *opener;
static GtkWidget *day_revealer, *day_list;  /* the chosen day's events, under the month */
static int chosen_year, chosen_month, chosen_day; /* 0: no day chosen */
static GdkMonitor *panel_monitor;
static gboolean flat, x11;
static FgPanelMotion panel_slide;
static guint dnd_handler;
static int shown_year, shown_month;

static void rebuild_list(void);
static FgOutsideCatcher *catcher; /* clicks on the other outputs close the panel */
static GSettings *size_prefs;      /* org.stillo.desktop, when it has notification-center-width */
static int panel_width = WIDTH;
static int resizing;               /* -1 or 1 while a side edge is dragged */
static double resize_from;
static int resize_start;
static void update_indicators(void);
static void dnd_look(void);
static void drop_read(void);

static void style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static void note_free(gpointer data) {
    Note *note = data;
    g_free(note->app); g_free(note->summary); g_free(note->body); g_free(note->icon); g_free(note->entry);
    g_free(note->sender);
    g_free(note);
}

static void group_free(gpointer data) {
    Group *group = data;
    g_ptr_array_unref(group->notes);
    g_free(group);
}

/* ---- The store ---- */

static void dunst_do(const char *method, GVariant *args) {
    if (!bus) return;
    g_dbus_connection_call(bus, DUNST, DUNST_PATH, DUNST_CMD, method, args, NULL, G_DBUS_CALL_FLAGS_NONE,
                           2000, NULL, NULL, NULL);
}

static const char *text_of(GVariant *entry, const char *key) {
    GVariant *value = g_variant_lookup_value(entry, key, G_VARIANT_TYPE_STRING);
    if (!value) return "";
    const char *text = g_variant_get_string(value, NULL);
    g_variant_unref(value); /* the string stays owned by the entry */
    return text;
}

/* Markup is stripped so a sender cannot style or hide text in the shell. */
static char *plain(const char *text) {
    char *stripped = NULL;
    if (!pango_parse_markup(text, -1, 0, NULL, &stripped, NULL, NULL)) stripped = g_strdup(text);
    return g_strstrip(g_strdelimit(stripped, "\t\r", ' '));
}

static int newest_first(gconstpointer a, gconstpointer b) {
    const Note *x = *(Note *const *)a, *y = *(Note *const *)b;
    return x->stamp < y->stamp ? 1 : x->stamp > y->stamp ? -1 : 0;
}

static void history_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    g_ptr_array_set_size(notes, 0);
    have_service = reply != NULL;
    if (reply) {
        GVariant *list = g_variant_get_child_value(reply, 0);
        for (gsize i = 0; i < g_variant_n_children(list); i++) {
            GVariant *entry = g_variant_get_child_value(list, i);
            Note *note = g_new0(Note, 1);
            gint32 id = 0;
            g_variant_lookup(entry, "id", "i", &id);
            note->id = (guint)id;
            g_variant_lookup(entry, "timestamp", "x", &note->stamp);
            const char *app = text_of(entry, "appname");
            /* Valent shows the phone's notifications (and its own pairing and battery notices). */
            note->app = g_strdup(!*app ? "Other" : g_str_equal(app, "Valent") ? "Phone" : app);
            note->sender = g_strdup(app);
            note->summary = plain(text_of(entry, "summary"));
            note->body = plain(text_of(entry, "body"));
            note->icon = g_strdup(text_of(entry, "icon_path"));
            note->entry = g_strdup(text_of(entry, "desktop_entry"));
            fg_banners_record(note->sender, note->entry);
            const char *urgency = text_of(entry, "urgency");
            note->critical = g_ascii_strcasecmp(urgency, "critical") == 0;
            g_ptr_array_add(notes, note);
            g_variant_unref(entry);
        }
        g_ptr_array_sort(notes, newest_first);
        g_variant_unref(list);
        g_variant_unref(reply);
        drop_read();
    }
    update_indicators();
    if (window && !panel_slide.closing) rebuild_list();
}

static void paused_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    GVariant *value;
    g_variant_get(reply, "(v)", &value);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) paused = g_variant_get_boolean(value);
    g_variant_unref(value);
    g_variant_unref(reply);
    update_indicators();
    if (dnd_switch && gtk_switch_get_active(GTK_SWITCH(dnd_switch)) != paused) {
        g_signal_handler_block(dnd_switch, dnd_handler);
        gtk_switch_set_active(GTK_SWITCH(dnd_switch), paused);
        g_signal_handler_unblock(dnd_switch, dnd_handler);
        dnd_look();
    }
}

static gboolean refresh(gpointer data) {
    (void)data;
    refresh_source = 0;
    if (!bus) return G_SOURCE_REMOVE;
    /* No auto-start: the shell must not launch a notification service of its own. */
    g_dbus_connection_call(bus, DUNST, DUNST_PATH, DUNST_CMD, "NotificationListHistory", NULL,
                           G_VARIANT_TYPE("(aa{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, history_ready, NULL);
    g_dbus_connection_call(bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", DUNST_CMD, "paused"), G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, paused_ready, NULL);
    return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
    if (refresh_source) g_source_remove(refresh_source);
    refresh_source = g_timeout_add(120, refresh, NULL);
}

/* A notification enters the history when it closes; the paused and history-length properties change too. */
static void dunst_signal(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    refresh_soon();
}

static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (g_str_equal(name, DUNST)) refresh_soon();
}

/* ---- Banners the user handled ----
 * A banner that was clicked (its app opened through the notification's default action) or dismissed by
 * hand has been seen, so it is taken out of the center; only what timed out or waited behind Do Not
 * Disturb stays there. dunst tells only the sending app when a notification closes, so a monitor
 * connection watches for NotificationClosed with reason 2 (dismissed by the user). */

typedef struct {
    char *appname, *entry;
} Sent;

static gboolean record_sender(gpointer data) {
    Sent *sent = data;
    fg_banners_record(sent->appname, sent->entry);
    g_free(sent->appname);
    g_free(sent->entry);
    g_free(sent);
    return G_SOURCE_REMOVE;
}

/* dunst closes a notification it keeps for the center only (skip_display) at once, with the same reason
 * as a dismissal. A "dismissal" of a sender's notification within half a second of its Notify call is that,
 * not a person, so the notification stays in the center. Touched only on GDBus's worker thread. */
static GHashTable *last_notify; /* sender's unique name -> monotonic time of its last Notify call */

static gboolean just_sent(const char *sender) {
    if (!sender || !last_notify) return FALSE;
    gpointer when = g_hash_table_lookup(last_notify, sender);
    return when && g_get_monotonic_time() - *(gint64 *)when < G_USEC_PER_SEC / 2;
}

static void note_sent(const char *sender) {
    if (!sender) return;
    if (!last_notify) last_notify = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (g_hash_table_size(last_notify) > 256) g_hash_table_remove_all(last_notify);
    gint64 *when = g_new(gint64, 1);
    *when = g_get_monotonic_time();
    g_hash_table_insert(last_notify, g_strdup(sender), when);
}

static gboolean forget_handled(gpointer data) {
    guint id = GPOINTER_TO_UINT(data);
    dunst_do("NotificationRemoveFromHistory", g_variant_new("(u)", id));
    return G_SOURCE_REMOVE;
}

/* Runs on GDBus's worker thread: hand the id to the main loop. A notification leaves the center when the
 * user clicked or dismissed its banner (closed with reason 2), when its app withdrew it while it was on
 * screen (reason 3), or when its app withdraws it later with CloseNotification, as chat apps do once the
 * conversation is read: dunst ignores that call for a notification already in its history. */
static GDBusMessage *closed_filter(GDBusConnection *connection, GDBusMessage *message, gboolean incoming,
                                   gpointer data) {
    (void)connection; (void)data;
    if (!incoming) return message;
    GDBusMessageType type = g_dbus_message_get_message_type(message);
    if (type != G_DBUS_MESSAGE_TYPE_SIGNAL && type != G_DBUS_MESSAGE_TYPE_METHOD_CALL) return message;
    const char *member = g_dbus_message_get_member(message);
    GVariant *body = g_dbus_message_get_body(message);
    if (g_strcmp0(g_dbus_message_get_path(message), DUNST_PATH) == 0 && body) {
        guint32 id, reason;
        if (type == G_DBUS_MESSAGE_TYPE_SIGNAL && g_strcmp0(member, "NotificationClosed") == 0 &&
            g_variant_is_of_type(body, G_VARIANT_TYPE("(uu)"))) {
            g_variant_get(body, "(uu)", &id, &reason);
            gboolean kept = reason == 2 && just_sent(g_dbus_message_get_destination(message));
            if ((reason == 2 || reason == 3) && !kept) g_idle_add(forget_handled, GUINT_TO_POINTER(id));
        } else if (type == G_DBUS_MESSAGE_TYPE_METHOD_CALL && g_strcmp0(member, "Notify") == 0 &&
                   g_variant_is_of_type(body, G_VARIANT_TYPE("(susssasa{sv}i)"))) {
            /* A new notification: Settings lists its app from now on, and its banner gets the app's icon. */
            note_sent(g_dbus_message_get_sender(message));
            Sent *sent = g_new0(Sent, 1);
            GVariant *hints = g_variant_get_child_value(body, 6);
            g_variant_get_child(body, 0, "s", &sent->appname);
            if (!g_variant_lookup(hints, "desktop-entry", "s", &sent->entry)) sent->entry = g_strdup("");
            g_variant_unref(hints);
            g_idle_add(record_sender, sent);
        } else if (type == G_DBUS_MESSAGE_TYPE_METHOD_CALL && g_strcmp0(member, "CloseNotification") == 0 &&
                   g_variant_is_of_type(body, G_VARIANT_TYPE("(u)"))) {
            g_variant_get(body, "(u)", &id);
            g_idle_add(forget_handled, GUINT_TO_POINTER(id));
        }
    }
    g_object_unref(message);
    return NULL;
}

static void watch_handled(void) {
    g_autoptr(GError) error = NULL;
    g_autofree char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!address) return;
    GDBusConnection *monitor = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    if (!monitor) {
        g_message("Clicked banners stay in the notification center: %s", error->message);
        return;
    }
    g_dbus_connection_add_filter(monitor, closed_filter, NULL, NULL);
    const char *rules[] = {"type='signal',interface='org.freedesktop.Notifications',member='NotificationClosed'",
                           "type='method_call',interface='org.freedesktop.Notifications',member='CloseNotification'",
                           "type='method_call',interface='org.freedesktop.Notifications',member='Notify'",
                           NULL};
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(monitor, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus.Monitoring", "BecomeMonitor", g_variant_new("(^asu)", rules, 0u), NULL,
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    if (!reply) {
        g_message("Clicked banners stay in the notification center: %s", error->message);
        g_object_unref(monitor);
    }
    /* On success the connection stays open for the life of the shell. */
}

static guint unseen(void) {
    guint count = 0;
    for (guint i = 0; i < notes->len; i++)
        if (((Note *)g_ptr_array_index(notes, i))->stamp > seen_until) count++;
    return count;
}

/* Unseen notifications from one app since a monotonic time, for the dock's badge fallback. The app name is
 * dunst's appname. */
guint fg_notification_unseen_for(const char *app, gint64 since) {
    guint count = 0;
    for (guint i = 0; notes && app && i < notes->len; i++) {
        Note *note = g_ptr_array_index(notes, i);
        if (note->stamp > MAX(seen_until, since) && g_ascii_strcasecmp(note->app, app) == 0) count++;
    }
    return count;
}

static GSList *unseen_watchers; /* (callback, data) pairs, stored as consecutive nodes */

void fg_notification_watch_unseen(void (*callback)(gpointer), gpointer data) {
    unseen_watchers = g_slist_append(unseen_watchers, (gpointer)callback);
    unseen_watchers = g_slist_append(unseen_watchers, data);
}

static void notify_unseen_watchers(void) {
    for (GSList *l = unseen_watchers; l && l->next; l = l->next->next)
        ((void (*)(gpointer))l->data)(l->next->data);
}

static void update_indicators(void) {
    notify_unseen_watchers();
    guint count = unseen();
    char *text = g_strdup_printf("%u", MIN(count, 99u));
    char *name = count ? g_strdup_printf("Notifications and calendar, %u new", count)
                       : g_strdup(paused ? "Notifications and calendar, do not disturb"
                                         : "Notifications and calendar");
    for (guint i = 0; i < indicators->len; i++) {
        GtkWidget *button = g_ptr_array_index(indicators, i);
        GtkWidget *badge = g_object_get_data(G_OBJECT(button), "fg-badge");
        GtkWidget *moon = g_object_get_data(G_OBJECT(button), "fg-moon");
        gtk_label_set_text(GTK_LABEL(badge), text);
        gtk_widget_set_visible(badge, count > 0);
        gtk_widget_set_visible(moon, paused);
        atk_object_set_name(gtk_widget_get_accessible(button), name);
    }
    g_free(name);
    g_free(text);
}

/* ---- Cards ---- */

/* The app a notification came from: its desktop-entry hint, else the best search match for its name. */
static GDesktopAppInfo *app_for(const char *app, const char *entry) {
    if (entry && *entry) {
        char *id = g_str_has_suffix(entry, ".desktop") ? g_strdup(entry) : g_strconcat(entry, ".desktop", NULL);
        GDesktopAppInfo *info = g_desktop_app_info_new(id);
        g_free(id);
        if (info) return info;
    }
    if (!app || !*app || g_str_equal(app, "Other")) return NULL;
    /* An app whose name matches exactly wins; else the search's best hit. */
    char *chosen = NULL;
    char ***found = g_desktop_app_info_search(app);
    for (int i = 0; found[i]; i++)
        for (int j = 0; found[i][j]; j++) {
            GDesktopAppInfo *info = g_desktop_app_info_new(found[i][j]);
            if (!info) continue;
            gboolean exact = g_ascii_strcasecmp(g_app_info_get_name(G_APP_INFO(info)), app) == 0;
            g_object_unref(info);
            if (exact || !chosen) {
                g_free(chosen);
                chosen = g_strdup(found[i][j]);
            }
            if (exact) goto done;
        }
done:
    for (int i = 0; found[i]; i++) g_strfreev(found[i]);
    g_free(found);
    GDesktopAppInfo *best = chosen ? g_desktop_app_info_new(chosen) : NULL;
    g_free(chosen);
    return best;
}

/* ---- Read in the app ----
 * With notification-clear-when-read on, the app whose window has the keyboard counts as read: its
 * notifications leave the center when it comes to the front, and ones that arrive while it is in front
 * do not stay. */

static GSettings *read_prefs;     /* org.stillo.desktop, when it has notification-clear-when-read */
static char *front_app;           /* desktop id of the app whose window is in front, or NULL */
static GHashTable *note_apps;     /* "appname\nentry" -> desktop id ("" when none) */

static const char *note_app_id(const Note *note) {
    char *key = g_strconcat(note->app, "\n", note->entry ? note->entry : "", NULL);
    const char *id = g_hash_table_lookup(note_apps, key);
    if (id) {
        g_free(key);
        return id;
    }
    GDesktopAppInfo *info = app_for(note->app, note->entry);
    char *found = g_strdup(info && g_app_info_get_id(G_APP_INFO(info)) ? g_app_info_get_id(G_APP_INFO(info)) : "");
    if (info) g_object_unref(info);
    g_hash_table_insert(note_apps, key, found);
    return found;
}

static void drop_read(void) {
    if (!front_app || !read_prefs || !g_settings_get_boolean(read_prefs, "notification-clear-when-read")) return;
    gboolean dropped = FALSE;
    for (guint i = notes->len; i-- > 0;) {
        Note *note = g_ptr_array_index(notes, i);
        if (g_strcmp0(note_app_id(note), front_app) != 0) continue;
        dunst_do("NotificationRemoveFromHistory", g_variant_new("(u)", note->id));
        g_ptr_array_remove_index(notes, i);
        dropped = TRUE;
    }
    if (dropped) {
        update_indicators();
        if (window && !panel_slide.closing) rebuild_list();
    }
}

static void tasks_changed(gpointer data) {
    (void)data;
    const char *id = NULL;
    GPtrArray *list = fg_tasks_list();
    for (guint i = 0; i < list->len && !id; i++) {
        FgTask *task = g_ptr_array_index(list, i);
        GDesktopAppInfo *info = task->active ? fg_task_app(task) : NULL;
        if (info) id = g_app_info_get_id(G_APP_INFO(info));
    }
    gboolean changed = g_strcmp0(id, front_app) != 0;
    if (changed) {
        g_free(front_app);
        front_app = g_strdup(id);
    }
    g_ptr_array_unref(list);
    if (changed) drop_read();
}

static gboolean watch_front_app(gpointer data) {
    (void)data;
    fg_tasks_init(); /* already running in the shell; harmless if not */
    fg_tasks_watch(tasks_changed, NULL);
    tasks_changed(NULL);
    return G_SOURCE_REMOVE;
}

static void read_setting_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    drop_read();
}

static void watch_read(void) {
    note_apps = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "notification-clear-when-read")) {
        read_prefs = g_settings_new("org.stillo.desktop");
        g_signal_connect(read_prefs, "changed::notification-clear-when-read", G_CALLBACK(read_setting_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    g_idle_add(watch_front_app, NULL);
}

static GIcon *icon_for_app(const char *app) {
    if (g_hash_table_contains(app_icons, app)) return g_hash_table_lookup(app_icons, app);
    GIcon *icon = NULL;
    if (g_str_equal(app, "Phone")) {
        const char *names[] = {"phone", "smartphone", "phone-symbolic"};
        icon = g_themed_icon_new_from_names((char **)names, G_N_ELEMENTS(names));
    } else {
        GDesktopAppInfo *info = app_for(app, NULL);
        GIcon *candidate = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
        if (candidate) icon = g_object_ref(candidate);
        if (info) g_object_unref(info);
    }
    g_hash_table_insert(app_icons, g_strdup(app), icon);
    return icon;
}

static GtkWidget *app_image(const char *app, const char *path, int size) {
    if (path && *path && g_path_is_absolute(path)) {
        GdkPixbuf *pixels = gdk_pixbuf_new_from_file_at_scale(path, size, size, TRUE, NULL);
        if (pixels) {
            GtkWidget *image = gtk_image_new_from_pixbuf(pixels);
            g_object_unref(pixels);
            return image;
        }
    }
    GIcon *icon = icon_for_app(app);
    GtkWidget *image = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND)
                            : gtk_image_new_from_icon_name(path && *path && !g_path_is_absolute(path) ? path
                                  : "preferences-system-notifications-symbolic", GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    return image;
}

static char *when(gint64 stamp) {
    gint64 ago = MAX(0, g_get_monotonic_time() - stamp);
    if (ago < G_GINT64_CONSTANT(60) * G_USEC_PER_SEC) return g_strdup("now");
    if (ago < G_GINT64_CONSTANT(3600) * G_USEC_PER_SEC) return g_strdup_printf("%" G_GINT64_FORMAT "m ago", ago / 60 / G_USEC_PER_SEC);
    GDateTime *now = g_date_time_new_now_local();
    GDateTime *then = g_date_time_add(now, -ago);
    int days = g_date_time_get_day_of_year(now) - g_date_time_get_day_of_year(then);
    if (g_date_time_get_year(now) != g_date_time_get_year(then)) days = 9;
    char *text = days == 0 ? g_date_time_format(then, "%H:%M")
               : days == 1 ? g_strdup("Yesterday")
               : days < 7 ? g_date_time_format(then, "%A") : g_date_time_format(then, "%e %b");
    g_date_time_unref(then);
    g_date_time_unref(now);
    return g_strstrip(text);
}

static void close_panel(void);

static void forget_ids(GArray *ids) {
    for (guint i = 0; i < ids->len; i++) {
        guint id = g_array_index(ids, guint, i);
        dunst_do("NotificationRemoveFromHistory", g_variant_new("(u)", id));
        for (guint j = 0; j < notes->len; j++)
            if (((Note *)g_ptr_array_index(notes, j))->id == id) {
                g_ptr_array_remove_index(notes, j);
                break;
            }
    }
    rebuild_list();
    update_indicators();
}

static void dismiss(GtkButton *button, gpointer data) {
    (void)button;
    GArray *ids = g_array_new(FALSE, FALSE, sizeof(guint));
    guint id = GPOINTER_TO_UINT(data);
    g_array_append_val(ids, id);
    forget_ids(ids);
    g_array_unref(ids);
}

static void dismiss_group(GtkButton *button, gpointer data) {
    (void)data;
    const char *app = g_object_get_data(G_OBJECT(button), "fg-app");
    GArray *ids = g_array_new(FALSE, FALSE, sizeof(guint));
    for (guint i = 0; i < notes->len; i++) {
        Note *note = g_ptr_array_index(notes, i);
        if (g_str_equal(note->app, app)) g_array_append_val(ids, note->id);
    }
    g_hash_table_remove(expanded, app);
    forget_ids(ids);
    g_array_unref(ids);
}

static void clear_all(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    dunst_do("NotificationClearHistory", NULL);
    g_ptr_array_set_size(notes, 0);
    g_hash_table_remove_all(expanded);
    rebuild_list();
    update_indicators();
}

static void set_expanded(const char *app, gboolean open) {
    if (open) g_hash_table_add(expanded, g_strdup(app));
    else g_hash_table_remove(expanded, app);
    rebuild_list();
}

static void toggle_group(GtkButton *button, gpointer data) {
    (void)data;
    const char *app = g_object_get_data(G_OBJECT(button), "fg-app");
    set_expanded(app, !g_hash_table_contains(expanded, app));
}

static Note *note_with_id(guint id) {
    for (guint i = 0; i < notes->len; i++) {
        Note *note = g_ptr_array_index(notes, i);
        if (note->id == id) return note;
    }
    return NULL;
}

/* Clicking a collapsed stack opens it. Clicking a single card opens the app it came from and takes the
 * notification out of the center. When no app is known (a phone notification, a script), the notification
 * is shown again with its actions instead. */
static void activate_card(GtkWidget *card) {
    const char *app = g_object_get_data(G_OBJECT(card), "fg-app");
    if (g_object_get_data(G_OBJECT(card), "fg-stack-top")) {
        set_expanded(app, TRUE);
        return;
    }
    guint id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(card), "fg-id"));
    Note *note = note_with_id(id);
    GDesktopAppInfo *info = note ? app_for(note->app, note->entry) : NULL;
    if (info && fg_shell_launch(G_APP_INFO(info), card)) {
        dunst_do("NotificationRemoveFromHistory", g_variant_new("(u)", id));
        g_ptr_array_remove(notes, note);
        update_indicators();
    } else {
        dunst_do("NotificationPopHistory", g_variant_new("(u)", id));
    }
    if (info) g_object_unref(info);
    close_panel();
}

/* ---- An app's options: mute it, keep it in the center only, or open its settings ----
 * The "…" button of a stack, or a right click on a card, opens a row of pills under the app's name. The
 * row lives in the panel itself, so it needs no pop-up surface or grab of its own on either display server.
 * Choices are saved in notification-apps, which the banner rules follow from the next notification on. */

static GSettings *app_prefs;      /* org.stillo.desktop, when it has notification-apps */
static GHashTable *app_keys;      /* "appname\nentry" -> notification-apps key */
static char *options_app;         /* the group whose options row is open, or NULL */

static const char *key_of(const Note *note) {
    char *seen = g_strconcat(note->sender ? note->sender : "", "\n", note->entry ? note->entry : "", NULL);
    const char *key = g_hash_table_lookup(app_keys, seen);
    if (key) {
        g_free(seen);
        return key;
    }
    char *found = fg_note_app_key(note->sender, note->entry);
    g_hash_table_insert(app_keys, seen, found);
    return found;
}

/* The app's saved choices; a sender Settings has not listed yet is recorded first. */
static FgNoteApp *choices_of(const Note *note) {
    if (!app_prefs) return NULL;
    FgNoteApp *app = fg_note_app_get(app_prefs, key_of(note));
    if (!app) {
        fg_banners_record(note->sender, note->entry);
        app = fg_note_app_get(app_prefs, key_of(note));
    }
    return app;
}

static void show_options(const char *app) {
    gboolean same = g_strcmp0(options_app, app) == 0;
    g_free(options_app);
    options_app = same ? NULL : g_strdup(app);
    if (window && !panel_slide.closing) rebuild_list();
}

static void option_chosen(GtkButton *button, gpointer data) {
    (void)data;
    const char *key = g_object_get_data(G_OBJECT(button), "fg-key");
    const char *choice = g_object_get_data(G_OBJECT(button), "fg-choice");
    if (g_str_equal(choice, "settings")) {
        char *argv[] = {"stillo-settings", "--page", "notifications", "--notification-app", (char *)key, NULL};
        g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
        g_clear_pointer(&options_app, g_free);
        close_panel();
        return;
    }
    fg_note_app_set(app_prefs, key, choice, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "fg-on")));
    g_clear_pointer(&options_app, g_free);
    if (window && !panel_slide.closing) rebuild_list();
}

static GtkWidget *option_pill(GtkWidget *row, const char *icon, const char *label, const char *key,
                              const char *choice, gboolean on) {
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    GtkWidget *inside = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    if (icon) {
        GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
        gtk_image_set_pixel_size(GTK_IMAGE(image), 13);
        gtk_box_pack_start(GTK_BOX(inside), image, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(inside), gtk_label_new(label), FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), inside);
    style(button, "fg-nc-option");
    g_object_set_data_full(G_OBJECT(button), "fg-key", g_strdup(key), g_free);
    g_object_set_data(G_OBJECT(button), "fg-choice", (gpointer)choice);
    g_object_set_data(G_OBJECT(button), "fg-on", GINT_TO_POINTER(on));
    g_signal_connect(button, "clicked", G_CALLBACK(option_chosen), NULL);
    gtk_box_pack_start(GTK_BOX(row), button, FALSE, FALSE, 0);
    return button;
}

/* The pills for one app, in a revealer that slides open under its name. */
static GtkWidget *options_row(const Note *note) {
    g_autoptr(FgNoteApp) app = choices_of(note);
    if (!app) return NULL;
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    style(row, "fg-nc-options");
    char *mute = g_strdup_printf(app->allow ? "Mute %s" : "Unmute %s", note->app);
    GtkWidget *first = option_pill(row, app->allow ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic",
                                   mute, app->key, "allow", !app->allow);
    gtk_widget_set_tooltip_text(first, app->allow ? "No banners, sounds or entries here from now on"
                                                  : "Notify again");
    g_free(mute);
    if (app->allow) {
        GtkWidget *quiet = option_pill(row, NULL, app->banners ? "Center Only" : "Show Banners", app->key, "banners",
                                       !app->banners);
        gtk_widget_set_tooltip_text(quiet, app->banners ? "Keep notifications here, without banners"
                                                        : "Show banners again");
    }
    option_pill(row, NULL, "Settings…", app->key, "settings", FALSE);
    GtkWidget *reveal = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(reveal), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(reveal), 160);
    gtk_container_add(GTK_CONTAINER(reveal), row);
    return reveal;
}

static void more_clicked(GtkButton *button, gpointer data) {
    (void)data;
    show_options(g_object_get_data(G_OBJECT(button), "fg-app"));
}

static gboolean card_pressed(GtkWidget *card, GdkEventButton *event, gpointer data) {
    (void)data;
    if (event->type == GDK_BUTTON_RELEASE && event->button == GDK_BUTTON_SECONDARY && app_prefs) {
        show_options(g_object_get_data(G_OBJECT(card), "fg-app"));
        return TRUE;
    }
    if (event->type != GDK_BUTTON_RELEASE || event->button != GDK_BUTTON_PRIMARY) return FALSE;
    activate_card(card);
    return TRUE;
}

static gboolean card_key(GtkWidget *card, GdkEventKey *event, gpointer data) {
    (void)data;
    if (event->keyval != GDK_KEY_Return && event->keyval != GDK_KEY_KP_Enter && event->keyval != GDK_KEY_space)
        return FALSE;
    activate_card(card);
    return TRUE;
}

/* An event box has no hover state of its own; set it so the dismiss button can fade in with CSS. */
static gboolean card_crossing(GtkWidget *card, GdkEventCrossing *event, gpointer data) {
    (void)data;
    if (event->detail == GDK_NOTIFY_INFERIOR) return FALSE;
    if (event->type == GDK_ENTER_NOTIFY) gtk_widget_set_state_flags(card, GTK_STATE_FLAG_PRELIGHT, FALSE);
    else gtk_widget_unset_state_flags(card, GTK_STATE_FLAG_PRELIGHT);
    return FALSE;
}

static GtkWidget *round_button(const char *icon, const char *name, const char *css) {
    GtkWidget *button = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(button, name);
    atk_object_set_name(gtk_widget_get_accessible(button), name);
    style(button, css);
    return button;
}

/* The time and the dismiss button share the card's corner; hovering the card swaps them. */
static void card_state(GtkWidget *card, GtkStateFlags old, gpointer data) {
    (void)old; (void)data;
    GtkWidget *corner = g_object_get_data(G_OBJECT(card), "fg-corner");
    if (!corner) return;
    GtkStateFlags now = gtk_widget_get_state_flags(card);
    gboolean hot = (now & (GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_FOCUSED)) != 0;
    gtk_stack_set_visible_child_name(GTK_STACK(corner), hot ? "close" : "time");
}

static GtkWidget *card_new(Note *note, gboolean stack_top, guint hidden) {
    GtkWidget *card = gtk_event_box_new();
    gtk_widget_set_can_focus(card, TRUE);
    gtk_widget_add_events(card, GDK_BUTTON_RELEASE_MASK | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(card), FALSE);
    style(card, "fg-nc-hit");
    g_object_set_data_full(G_OBJECT(card), "fg-app", g_strdup(note->app), g_free);
    g_object_set_data(G_OBJECT(card), "fg-id", GUINT_TO_POINTER(note->id));
    if (stack_top) g_object_set_data(G_OBJECT(card), "fg-stack-top", GINT_TO_POINTER(1));
    g_signal_connect(card, "button-release-event", G_CALLBACK(card_pressed), NULL);
    g_signal_connect(card, "key-press-event", G_CALLBACK(card_key), NULL);
    g_signal_connect(card, "enter-notify-event", G_CALLBACK(card_crossing), NULL);
    g_signal_connect(card, "leave-notify-event", G_CALLBACK(card_crossing), NULL);
    g_signal_connect(card, "state-flags-changed", G_CALLBACK(card_state), NULL);

    /* An event box draws no CSS border or padding; the box inside is the card people see. */
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
    style(row, "fg-nc-card");
    if (note->critical) style(row, "fg-nc-critical");
    gtk_container_add(GTK_CONTAINER(card), row);
    GtkWidget *icon = app_image(note->app, note->icon, 34);
    gtk_widget_set_valign(icon, GTK_ALIGN_START);
    style(icon, "fg-nc-icon");
    gtk_box_pack_start(GTK_BOX(row), icon, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(text), top, FALSE, FALSE, 0);
    GtkWidget *summary = gtk_label_new(*note->summary ? note->summary : note->app);
    gtk_label_set_xalign(GTK_LABEL(summary), 0);
    gtk_label_set_ellipsize(GTK_LABEL(summary), PANGO_ELLIPSIZE_END);
    style(summary, "fg-nc-summary");
    gtk_box_pack_start(GTK_BOX(top), summary, TRUE, TRUE, 0);
    char *age = when(note->stamp);
    GtkWidget *time = gtk_label_new(age);
    g_free(age);
    style(time, "fg-nc-time");
    gtk_widget_set_valign(time, GTK_ALIGN_START);
    GtkWidget *close = round_button("window-close-symbolic", "Dismiss", "fg-nc-dismiss");
    g_signal_connect(close, "clicked", G_CALLBACK(dismiss), GUINT_TO_POINTER(note->id));
    GtkWidget *corner = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(corner), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(corner), 120);
    gtk_stack_set_hhomogeneous(GTK_STACK(corner), FALSE);
    gtk_stack_add_named(GTK_STACK(corner), time, "time");
    gtk_stack_add_named(GTK_STACK(corner), close, "close");
    g_object_set_data(G_OBJECT(card), "fg-corner", corner);
    gtk_box_pack_end(GTK_BOX(top), corner, FALSE, FALSE, 0);
    if (*note->body) {
        GtkWidget *body = gtk_label_new(note->body);
        gtk_label_set_xalign(GTK_LABEL(body), 0);
        gtk_label_set_line_wrap(GTK_LABEL(body), TRUE);
        gtk_label_set_line_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_lines(GTK_LABEL(body), stack_top ? 2 : 3);
        gtk_label_set_ellipsize(GTK_LABEL(body), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(body), 30);
        style(body, "fg-nc-body");
        gtk_box_pack_start(GTK_BOX(text), body, FALSE, FALSE, 0);
    }
    if (hidden) {
        char *more = g_strdup_printf("%u more from %s", hidden, note->app);
        GtkWidget *label = gtk_label_new(more);
        g_free(more);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        style(label, "fg-nc-more");
        gtk_box_pack_start(GTK_BOX(text), label, FALSE, FALSE, 0);
    }
    char *name = g_strdup_printf("%s: %s. %s", note->app, *note->summary ? note->summary : "notification",
                                 stack_top ? "Press to show all" : "Press to show again with its actions");
    atk_object_set_name(gtk_widget_get_accessible(card), name);
    g_free(name);
    return card;
}

static GtkWidget *group_new(Group *group) {
    gboolean open = g_hash_table_contains(expanded, group->app) && group->notes->len > 1;
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    style(box, "fg-nc-group");
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    style(header, "fg-nc-group-header");
    gtk_box_pack_start(GTK_BOX(box), header, FALSE, FALSE, 0);
    GtkWidget *name = gtk_label_new(group->app);
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    style(name, "fg-nc-group-name");
    gtk_box_pack_start(GTK_BOX(header), name, FALSE, FALSE, 0);
    Note *top = g_ptr_array_index(group->notes, 0);
    g_autoptr(FgNoteApp) choices = app_prefs ? fg_note_app_get(app_prefs, key_of(top)) : NULL;
    if (choices && (!choices->allow || !choices->banners)) {
        /* Quiet apps say so beside their name. */
        GtkWidget *mark = gtk_image_new_from_icon_name(choices->allow ? "notifications-disabled-symbolic"
                                                                      : "audio-volume-muted-symbolic", GTK_ICON_SIZE_MENU);
        gtk_image_set_pixel_size(GTK_IMAGE(mark), 12);
        const char *what = choices->allow ? "Banners off" : "Muted";
        gtk_widget_set_tooltip_text(mark, what);
        atk_object_set_name(gtk_widget_get_accessible(mark), what);
        style(mark, "fg-nc-quiet");
        gtk_box_pack_start(GTK_BOX(header), mark, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(header), gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0), TRUE, TRUE, 0);
    GtkWidget *clear = round_button("window-close-symbolic", "", "fg-nc-group-clear");
    char *clear_name = g_strdup_printf("Clear %s notifications", group->app);
    gtk_widget_set_tooltip_text(clear, clear_name);
    atk_object_set_name(gtk_widget_get_accessible(clear), clear_name);
    g_free(clear_name);
    g_object_set_data_full(G_OBJECT(clear), "fg-app", g_strdup(group->app), g_free);
    g_signal_connect(clear, "clicked", G_CALLBACK(dismiss_group), NULL);
    gtk_box_pack_end(GTK_BOX(header), clear, FALSE, FALSE, 0);
    if (app_prefs) {
        char *more_name = g_strdup_printf("%s notification options", group->app);
        GtkWidget *more = round_button("view-more-horizontal-symbolic", more_name, "fg-nc-group-more");
        g_free(more_name);
        g_object_set_data_full(G_OBJECT(more), "fg-app", g_strdup(group->app), g_free);
        if (g_strcmp0(options_app, group->app) == 0) gtk_widget_set_state_flags(more, GTK_STATE_FLAG_CHECKED, FALSE);
        g_signal_connect(more, "clicked", G_CALLBACK(more_clicked), NULL);
        gtk_box_pack_end(GTK_BOX(header), more, FALSE, FALSE, 0);
    }
    if (group->notes->len > 1) {
        GtkWidget *toggle = gtk_button_new_with_label(open ? "Show less" : "Show all");
        gtk_button_set_relief(GTK_BUTTON(toggle), GTK_RELIEF_NONE);
        style(toggle, "fg-nc-pill");
        gtk_widget_set_margin_end(toggle, 6);
        g_object_set_data_full(G_OBJECT(toggle), "fg-app", g_strdup(group->app), g_free);
        g_signal_connect(toggle, "clicked", G_CALLBACK(toggle_group), NULL);
        gtk_box_pack_end(GTK_BOX(header), toggle, FALSE, FALSE, 0);
    }

    if (app_prefs && g_strcmp0(options_app, group->app) == 0) {
        GtkWidget *options = options_row(top);
        if (options) {
            gtk_box_pack_start(GTK_BOX(box), options, FALSE, FALSE, 0);
            g_object_set_data(G_OBJECT(box), "fg-reveal-options", options);
        }
    }
    gboolean stacked = group->notes->len > 1 && !open;
    GtkWidget *first = card_new(g_ptr_array_index(group->notes, 0), stacked, stacked ? group->notes->len - 1 : 0);
    gtk_box_pack_start(GTK_BOX(box), first, FALSE, FALSE, 0);
    if (stacked) {
        /* Sheets peeking out under the top card show that more are stacked behind it. */
        GtkWidget *sheet = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        style(sheet, "fg-nc-sheet");
        gtk_widget_set_margin_start(sheet, 10);
        gtk_widget_set_margin_end(sheet, 10);
        gtk_box_pack_start(GTK_BOX(box), sheet, FALSE, FALSE, 0);
        if (group->notes->len > 2) {
            GtkWidget *back = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            style(back, "fg-nc-sheet");
            style(back, "fg-nc-sheet-back");
            gtk_widget_set_margin_start(back, 22);
            gtk_widget_set_margin_end(back, 22);
            gtk_box_pack_start(GTK_BOX(box), back, FALSE, FALSE, 0);
        }
    }
    GtkWidget *reveal = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(reveal), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(reveal), 220);
    GtkWidget *rest = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(rest, 8);
    gtk_container_add(GTK_CONTAINER(reveal), rest);
    for (guint i = 1; open && i < group->notes->len; i++) {
        GtkWidget *card = card_new(g_ptr_array_index(group->notes, i), FALSE, 0);
        gtk_box_pack_start(GTK_BOX(rest), card, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), reveal, FALSE, FALSE, 0);
    if (open) {
        /* Reveal after the first frame so the slide is seen. */
        g_object_set_data(G_OBJECT(box), "fg-reveal", reveal);
    }
    return box;
}

static void apply_width(int width);

/* Xorg: a popup keeps its height, so it is fitted again once a stack or an options row has opened. */
static void refit(GObject *revealer, GParamSpec *spec, gpointer data) {
    (void)revealer; (void)spec; (void)data;
    if (x11 && window && !panel_slide.closing) apply_width(panel_width);
}

static gboolean reveal_groups(gpointer data) {
    GtkWidget *box = data;
    GList *children = gtk_container_get_children(GTK_CONTAINER(box));
    for (GList *c = children; c; c = c->next) {
        GtkWidget *reveal = g_object_get_data(c->data, "fg-reveal");
        GtkWidget *options = g_object_get_data(c->data, "fg-reveal-options");
        for (int i = 0; i < 2; i++) {
            GtkWidget *revealer = i ? options : reveal;
            if (!revealer) continue;
            g_signal_connect(revealer, "notify::child-revealed", G_CALLBACK(refit), NULL);
            gtk_revealer_set_reveal_child(GTK_REVEALER(revealer), TRUE);
        }
    }
    g_list_free(children);
    g_object_unref(box);
    return G_SOURCE_REMOVE;
}

static GPtrArray *groups_of(void) {
    GPtrArray *groups = g_ptr_array_new_with_free_func(group_free);
    GHashTable *by_app = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < notes->len; i++) {
        Note *note = g_ptr_array_index(notes, i);
        Group *group = g_hash_table_lookup(by_app, note->app);
        if (!group) {
            group = g_new0(Group, 1);
            group->app = note->app;
            group->notes = g_ptr_array_new();
            g_hash_table_insert(by_app, note->app, group);
            g_ptr_array_add(groups, group); /* notes are newest first, so groups are too */
        }
        g_ptr_array_add(group->notes, note);
    }
    g_hash_table_unref(by_app);
    return groups;
}

static GtkWidget *empty_state(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    style(box, "fg-nc-empty");
    GtkWidget *icon = gtk_image_new_from_icon_name(have_service ? "preferences-system-notifications-symbolic"
                                                                : "dialog-warning-symbolic", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 30);
    gtk_box_pack_start(GTK_BOX(box), icon, FALSE, FALSE, 0);
    GtkWidget *title = gtk_label_new(have_service ? "No Notifications" : "Notifications unavailable");
    style(title, "fg-nc-empty-title");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    GtkWidget *detail = gtk_label_new(have_service ? "You're all caught up."
                                                   : "The notification service is not running.");
    style(detail, "fg-nc-muted");
    gtk_box_pack_start(GTK_BOX(box), detail, FALSE, FALSE, 0);
    return box;
}

static void rebuild_list(void) {
    if (!list_box) return;
    GList *old = gtk_container_get_children(GTK_CONTAINER(list_box));
    for (GList *c = old; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(old);
    char *count = notes->len ? g_strdup_printf("%u", notes->len) : g_strdup("");
    gtk_label_set_text(GTK_LABEL(count_label), count);
    g_free(count);
    gtk_widget_set_visible(count_label, notes->len > 0);
    gtk_widget_set_visible(clear_button, notes->len > 0);
    if (!notes->len) {
        gtk_box_pack_start(GTK_BOX(list_box), empty_state(), FALSE, FALSE, 0);
    } else {
        GPtrArray *groups = groups_of();
        for (guint i = 0; i < groups->len; i++)
            gtk_box_pack_start(GTK_BOX(list_box), group_new(g_ptr_array_index(groups, i)), FALSE, FALSE, 0);
        g_ptr_array_unref(groups);
    }
    gtk_widget_show_all(list_box);
    g_idle_add(reveal_groups, g_object_ref(list_box));
    refit(NULL, NULL, NULL); /* also lets the popup shrink when a stack or an options row closes */
}

/* ---- Calendar ---- */

static int first_weekday(void) {
#ifdef _NL_TIME_FIRST_WEEKDAY
    /* glibc: 1 is Sunday; the week-1stday reference is a Sunday for the Gregorian calendar. */
    union { unsigned int word; char *string; } first = {.string = nl_langinfo(_NL_TIME_FIRST_WEEKDAY)};
    int day = first.word & 0xff;
    if (day >= 1 && day <= 7) return (day - 1 + 6) % 7; /* 0 = Monday */
#endif
    return 0;
}

/* ---- Events of a day ---- */

static gint64 local_midnight(int y, int m, int d, int add) {
    GDateTime *day = g_date_time_new_local(y, m, d, 0, 0, 0);
    GDateTime *moved = g_date_time_add_days(day, add);
    gint64 t = g_date_time_to_unix(moved);
    g_date_time_unref(moved);
    g_date_time_unref(day);
    return t;
}

static GPtrArray *events_on(int y, int m, int d) {
    return fg_calendar_events_between(local_midnight(y, m, d, 0), local_midnight(y, m, d, 1));
}

/* A small rounded bar in the calendar's own color. */
static gboolean draw_swatch(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    GdkRGBA color;
    const char *hex = g_object_get_data(G_OBJECT(widget), "fg-color");
    if (!hex || !gdk_rgba_parse(&color, hex)) {
        GtkStyleContext *context = gtk_widget_get_style_context(widget);
        gtk_style_context_get_color(context, gtk_style_context_get_state(context), &color);
    }
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget), r = w / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, r, r, r, G_PI, 2 * G_PI);
    cairo_arc(cr, r, h - r, r, 0, G_PI);
    cairo_close_path(cr);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_fill(cr);
    return TRUE;
}

static char *hour_minute(gint64 t) {
    GDateTime *d = g_date_time_new_from_unix_local(t);
    char *s = g_date_time_format(d, "%H:%M");
    g_date_time_unref(d);
    return s;
}

static GtkWidget *event_row(FgCalendarEvent *e, gint64 day_start, gint64 day_end) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    style(row, "fg-nc-event");
    GtkWidget *swatch = gtk_drawing_area_new();
    gtk_widget_set_size_request(swatch, 4, -1);
    style(swatch, "fg-nc-event-swatch");
    g_object_set_data_full(G_OBJECT(swatch), "fg-color", g_strdup(e->color), g_free);
    g_signal_connect(swatch, "draw", G_CALLBACK(draw_swatch), NULL);
    gtk_box_pack_start(GTK_BOX(row), swatch, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    GtkWidget *title = gtk_label_new(e->title);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    style(title, "fg-nc-summary");
    gtk_box_pack_start(GTK_BOX(text), title, FALSE, FALSE, 0);
    char *when;
    if (e->all_day) {
        when = g_strdup("All day");
    } else {
        /* Times that fall outside this day say so instead of naming another day's clock. */
        char *a = e->start < day_start ? g_strdup("Earlier") : hour_minute(e->start);
        char *b = e->end > day_end ? g_strdup("later") : hour_minute(e->end);
        when = e->start == e->end ? g_strdup(a) : g_strdup_printf("%s – %s", a, b);
        g_free(a);
        g_free(b);
    }
    char *detail = *e->location ? g_strdup_printf("%s · %s", when, e->location) : g_strdup(when);
    GtkWidget *info = gtk_label_new(detail);
    gtk_label_set_xalign(GTK_LABEL(info), 0);
    gtk_label_set_ellipsize(GTK_LABEL(info), PANGO_ELLIPSIZE_END);
    style(info, "fg-nc-muted");
    gtk_box_pack_start(GTK_BOX(text), info, FALSE, FALSE, 0);
    char *spoken = g_strdup_printf("%s, %s, %s", e->title, detail, e->calendar);
    atk_object_set_name(gtk_widget_get_accessible(row), spoken);
    gtk_widget_set_tooltip_text(row, *e->calendar ? e->calendar : NULL);
    g_free(spoken);
    g_free(detail);
    g_free(when);
    return row;
}

static void fill_day_list(void) {
    if (!day_list) return;
    GList *old = gtk_container_get_children(GTK_CONTAINER(day_list));
    for (GList *c = old; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(old);
    if (!chosen_day) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(day_revealer), FALSE);
        return;
    }
    GDateTime *day = g_date_time_new_local(chosen_year, chosen_month, chosen_day, 0, 0, 0);
    char *name = g_date_time_format(day, "%A, %-d %B");
    g_date_time_unref(day);
    GtkWidget *heading = gtk_label_new(name);
    g_free(name);
    gtk_label_set_xalign(GTK_LABEL(heading), 0);
    style(heading, "fg-nc-day-heading");
    gtk_box_pack_start(GTK_BOX(day_list), heading, FALSE, FALSE, 0);
    gint64 from = local_midnight(chosen_year, chosen_month, chosen_day, 0);
    gint64 to = local_midnight(chosen_year, chosen_month, chosen_day, 1);
    GPtrArray *found = events_on(chosen_year, chosen_month, chosen_day);
    for (guint i = 0; i < found->len; i++)
        gtk_box_pack_start(GTK_BOX(day_list), event_row(g_ptr_array_index(found, i), from, to), FALSE, FALSE, 0);
    if (!found->len) {
        GtkWidget *none = gtk_label_new("No events");
        gtk_label_set_xalign(GTK_LABEL(none), 0);
        style(none, "fg-nc-muted");
        style(none, "fg-nc-no-events");
        gtk_box_pack_start(GTK_BOX(day_list), none, FALSE, FALSE, 0);
    }
    g_ptr_array_unref(found);
    gtk_widget_show_all(day_list);
    gtk_revealer_set_reveal_child(GTK_REVEALER(day_revealer), TRUE);
}

/* Dots under days that have events, then the open day's list. */
static void mark_days(void) {
    if (!day_grid) return;
    GList *cells = gtk_container_get_children(GTK_CONTAINER(day_grid));
    for (GList *c = cells; c; c = c->next) {
        GtkWidget *dot = g_object_get_data(G_OBJECT(c->data), "fg-dot");
        if (!dot) continue;
        int date = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(c->data), "fg-date"));
        GPtrArray *found = events_on(date / 10000, date / 100 % 100, date % 100);
        gtk_widget_set_opacity(dot, found->len ? 1.0 : 0.0);
        g_ptr_array_unref(found);
    }
    g_list_free(cells);
    fill_day_list();
}

static void events_changed(void) {
    mark_days();
}

static void day_clicked(GtkButton *button, gpointer data) {
    (void)data;
    int date = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "fg-date"));
    int y = date / 10000, m = date / 100 % 100, d = date % 100;
    if (y == chosen_year && m == chosen_month && d == chosen_day) {
        chosen_year = chosen_month = chosen_day = 0; /* a second click folds the list away */
    } else {
        chosen_year = y;
        chosen_month = m;
        chosen_day = d;
    }
    GList *cells = gtk_container_get_children(GTK_CONTAINER(day_grid));
    for (GList *c = cells; c; c = c->next) {
        GtkWidget *label = g_object_get_data(G_OBJECT(c->data), "fg-label");
        if (!label) continue;
        GtkStyleContext *context = gtk_widget_get_style_context(label);
        if (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(c->data), "fg-date")) == chosen_year * 10000 + chosen_month * 100 + chosen_day)
            gtk_style_context_add_class(context, "fg-nc-chosen");
        else
            gtk_style_context_remove_class(context, "fg-nc-chosen");
    }
    g_list_free(cells);
    fill_day_list();
}

/* A day of the month: its number with a dot under it, as a button that opens the day's events. */
static GtkWidget *day_cell(GtkWidget *label, int y, int m, int d) {
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    style(button, "fg-nc-day-button");
    GtkWidget *stack = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_container_add(GTK_CONTAINER(button), stack);
    gtk_widget_set_halign(label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(stack), label, FALSE, FALSE, 0);
    GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(dot, "fg-nc-dot");
    gtk_widget_set_halign(dot, GTK_ALIGN_CENTER);
    gtk_widget_set_opacity(dot, 0.0);
    gtk_box_pack_start(GTK_BOX(stack), dot, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(button), "fg-date", GINT_TO_POINTER(y * 10000 + m * 100 + d));
    g_object_set_data(G_OBJECT(button), "fg-dot", dot);
    g_object_set_data(G_OBJECT(button), "fg-label", label);
    GDateTime *date = g_date_time_new_local(y, m, d, 0, 0, 0);
    char *spoken = g_date_time_format(date, "%A %-d %B %Y");
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    g_free(spoken);
    g_date_time_unref(date);
    g_signal_connect(button, "clicked", G_CALLBACK(day_clicked), NULL);
    return button;
}

static void fill_month(void) {
    GList *old = gtk_container_get_children(GTK_CONTAINER(day_grid));
    for (GList *c = old; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(old);
    GDateTime *now = g_date_time_new_now_local();
    GDateTime *month = g_date_time_new_local(shown_year, shown_month, 1, 0, 0, 0);
    char *title = g_date_time_format(month, "%B %Y");
    gtk_label_set_text(GTK_LABEL(month_title), title);
    g_free(title);
    int start = first_weekday();
    GDateTime *monday = g_date_time_new_local(2024, 1, 1, 0, 0, 0); /* a Monday */
    for (int i = 0; i < 7; i++) {
        GDateTime *day = g_date_time_add_days(monday, (start + i) % 7);
        char *name = g_date_time_format(day, "%a");
        char *initial = g_utf8_substring(name, 0, 2);
        GtkWidget *label = gtk_label_new(initial);
        style(label, "fg-nc-weekday");
        gtk_grid_attach(GTK_GRID(day_grid), label, i, 0, 1, 1);
        g_free(initial);
        g_free(name);
        g_date_time_unref(day);
    }
    g_date_time_unref(monday);
    int lead = (g_date_time_get_day_of_week(month) - 1 - start + 7) % 7;
    GDateTime *cell = g_date_time_add_days(month, -lead);
    for (int i = 0; i < 42; i++) {
        char *number = g_strdup_printf("%d", g_date_time_get_day_of_month(cell));
        GtkWidget *label = gtk_label_new(number);
        g_free(number);
        style(label, "fg-nc-day");
        int y = g_date_time_get_year(cell), m = g_date_time_get_month(cell), d = g_date_time_get_day_of_month(cell);
        if (y == chosen_year && m == chosen_month && d == chosen_day) style(label, "fg-nc-chosen");
        gboolean inside = g_date_time_get_month(cell) == shown_month;
        if (!inside) style(label, "fg-nc-day-outside");
        if (g_date_time_get_year(cell) == g_date_time_get_year(now) &&
            g_date_time_get_day_of_year(cell) == g_date_time_get_day_of_year(now)) style(label, "fg-nc-today");
        else if (inside && (i % 7 + start) % 7 >= 5) style(label, "fg-nc-weekend");
        gtk_grid_attach(GTK_GRID(day_grid), day_cell(label, y, m, d), i % 7, 1 + i / 7, 1, 1);
        GDateTime *next = g_date_time_add_days(cell, 1);
        g_date_time_unref(cell);
        cell = next;
        /* Stop after the row that ends the month. */
        if (i % 7 == 6 && g_date_time_get_month(cell) != shown_month) break;
    }
    /* Ask for the events of every day on show; the dots and the list follow when they arrive. */
    gint64 grid_from = g_date_time_to_unix(month) - (gint64)lead * 86400;
    fg_calendar_events_show(grid_from - 3600, g_date_time_to_unix(cell) + 3600);
    g_date_time_unref(cell);
    gtk_widget_show_all(day_grid);
    mark_days();
    char *weekday = g_date_time_format(now, "%A");
    char *date = g_date_time_format(now, "%-d %B %Y");
    gtk_label_set_text(GTK_LABEL(weekday_title), weekday);
    gtk_label_set_text(GTK_LABEL(date_title), g_strstrip(date));
    g_free(weekday);
    g_free(date);
    g_date_time_unref(month);
    g_date_time_unref(now);
}

static void step_month(GtkButton *button, gpointer data) {
    (void)button;
    int step = GPOINTER_TO_INT(data);
    if (step == 0) {
        GDateTime *now = g_date_time_new_now_local();
        shown_year = g_date_time_get_year(now);
        shown_month = g_date_time_get_month(now);
        g_date_time_unref(now);
    } else {
        shown_month += step;
        if (shown_month < 1) { shown_month = 12; shown_year--; }
        if (shown_month > 12) { shown_month = 1; shown_year++; }
    }
    /* A day's list belongs to its month: turning the page folds it away. */
    if (chosen_month != shown_month || chosen_year != shown_year) chosen_year = chosen_month = chosen_day = 0;
    fill_month();
}

static GtkWidget *calendar_card(void) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    style(card, "fg-nc-panel");
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_box_pack_start(GTK_BOX(card), head, FALSE, FALSE, 0);
    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(head), titles, TRUE, TRUE, 0);
    weekday_title = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(weekday_title), 0);
    style(weekday_title, "fg-nc-weekday-title");
    gtk_box_pack_start(GTK_BOX(titles), weekday_title, FALSE, FALSE, 0);
    date_title = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(date_title), 0);
    style(date_title, "fg-nc-date-title");
    gtk_box_pack_start(GTK_BOX(titles), date_title, FALSE, FALSE, 0);

    GtkWidget *nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_box_pack_start(GTK_BOX(card), nav, FALSE, FALSE, 0);
    month_title = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(month_title), 0);
    style(month_title, "fg-nc-month");
    gtk_box_pack_start(GTK_BOX(nav), month_title, TRUE, TRUE, 4);
    GtkWidget *previous = round_button("go-previous-symbolic", "Previous month", "fg-nc-nav");
    GtkWidget *next = round_button("go-next-symbolic", "Next month", "fg-nc-nav");
    GtkWidget *today = round_button("media-record-symbolic", "This month", "fg-nc-nav");
    style(today, "fg-nc-nav-today");
    g_signal_connect(today, "clicked", G_CALLBACK(step_month), GINT_TO_POINTER(0));
    g_signal_connect(previous, "clicked", G_CALLBACK(step_month), GINT_TO_POINTER(-1));
    g_signal_connect(next, "clicked", G_CALLBACK(step_month), GINT_TO_POINTER(1));
    gtk_box_pack_start(GTK_BOX(nav), previous, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nav), today, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nav), next, FALSE, FALSE, 0);
    day_grid = gtk_grid_new();
    gtk_grid_set_column_homogeneous(GTK_GRID(day_grid), TRUE);
    gtk_grid_set_row_spacing(GTK_GRID(day_grid), 2);
    gtk_box_pack_start(GTK_BOX(card), day_grid, FALSE, FALSE, 0);
    day_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(day_revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(day_revealer), 180); /* none when animations are off */
    day_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    style(day_list, "fg-nc-day-list");
    gtk_container_add(GTK_CONTAINER(day_revealer), day_list);
    gtk_box_pack_start(GTK_BOX(card), day_revealer, FALSE, FALSE, 0);
    step_month(NULL, GINT_TO_POINTER(0));
    return card;
}

/* ---- Do Not Disturb ---- */

static void dnd_look(void) {
    if (!dnd_switch) return;
    GtkWidget *row = g_object_get_data(G_OBJECT(dnd_switch), "fg-row");
    if (paused) style(row, "fg-nc-dnd-on");
    else gtk_style_context_remove_class(gtk_widget_get_style_context(row), "fg-nc-dnd-on");
}

static void dnd_toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec; (void)data;
    paused = gtk_switch_get_active(toggle);
    if (bus) g_dbus_connection_call(bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", DUNST_CMD, "paused", g_variant_new_boolean(paused)), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL, NULL);
    dnd_look();
    update_indicators();
}

static GtkWidget *dnd_card(void) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
    style(row, "fg-nc-panel");
    style(row, "fg-nc-dnd");
    if (paused) style(row, "fg-nc-dnd-on");
    GtkWidget *badge = gtk_image_new_from_icon_name("weather-clear-night-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(badge), 16);
    style(badge, "fg-nc-dnd-icon");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(row), badge, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    GtkWidget *title = gtk_label_new("Do Not Disturb");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    style(title, "fg-nc-summary");
    gtk_box_pack_start(GTK_BOX(text), title, FALSE, FALSE, 0);
    GtkWidget *detail = gtk_label_new("Pop-ups wait until you turn this off");
    gtk_label_set_xalign(GTK_LABEL(detail), 0);
    style(detail, "fg-nc-muted");
    gtk_box_pack_start(GTK_BOX(text), detail, FALSE, FALSE, 0);
    dnd_switch = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(dnd_switch), paused);
    gtk_widget_set_valign(dnd_switch, GTK_ALIGN_CENTER);
    gtk_widget_set_sensitive(dnd_switch, have_service);
    atk_object_set_name(gtk_widget_get_accessible(dnd_switch), "Do Not Disturb");
    g_object_set_data(G_OBJECT(dnd_switch), "fg-row", row);
    dnd_handler = g_signal_connect(dnd_switch, "notify::active", G_CALLBACK(dnd_toggled), NULL);
    gtk_box_pack_end(GTK_BOX(row), dnd_switch, FALSE, FALSE, 0);
    return row;
}

/* ---- The panel and its motion ---- */

static void close_panel(void) {
    if (!window || panel_slide.closing) return;
    g_clear_pointer(&options_app, g_free);
    g_clear_pointer(&catcher, fg_outside_catcher_free);
    if (x11) {
        gdk_seat_ungrab(gdk_display_get_default_seat(gtk_widget_get_display(window)));
        gtk_grab_remove(window);
    }
    else gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    fg_panel_motion_set_open(&panel_slide, window, FALSE);
}

static void panel_destroyed(GtkWidget *widget, gpointer data) {
    (void)widget; (void)data;
    g_clear_pointer(&catcher, fg_outside_catcher_free);
    if (opener) gtk_style_context_remove_class(gtk_widget_get_style_context(opener), "fg-nc-open");
    g_clear_object(&opener);
    window = holder = face = list_box = count_label = clear_button = dnd_switch = scroll = NULL;
    month_title = day_grid = weekday_title = date_title = day_revealer = day_list = NULL;
    chosen_year = chosen_month = chosen_day = 0;
    panel_monitor = NULL;
    resizing = 0;
    panel_slide = (FgPanelMotion){0};
}

static int fitting_width(int wanted) {
    int limit = MAX_WIDTH;
    if (panel_monitor) {
        GdkRectangle area;
        gdk_monitor_get_geometry(panel_monitor, &area);
        limit = MIN(limit, area.width - 2 * SHADOW - 16);
    }
    return CLAMP(wanted, MIN_WIDTH, MAX(MIN_WIDTH, limit));
}

/* The panel stays centred under the clock, so both side edges move. */
static void apply_width(int width) {
    panel_width = fitting_width(width);
    if (!face) return;
    gtk_widget_set_size_request(face, panel_width, -1);
    if (x11 && panel_monitor) {
        GdkRectangle area;
        gdk_monitor_get_geometry(panel_monitor, &area);
        int outer = panel_width + (flat ? 0 : 2 * SHADOW);
        /* A popup keeps its old height unless asked: take the natural height at the new width. */
        int natural = 1;
        gtk_widget_get_preferred_height_for_width(holder, outer, NULL, &natural);
        gtk_window_resize(GTK_WINDOW(window), outer, MAX(1, natural));
        gtk_window_move(GTK_WINDOW(window), area.x + (area.width - outer) / 2, area.y + BAR_HEIGHT + (flat ? 6 : -8));
    }
}

static void width_changed(GSettings *settings, const char *key, gpointer data) {
    (void)data;
    if (!resizing) apply_width(g_settings_get_int(settings, key));
}

static void load_width(void) {
    if (!size_prefs) {
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "notification-center-width")) {
            size_prefs = g_settings_new("org.stillo.desktop");
            g_signal_connect(size_prefs, "changed::notification-center-width", G_CALLBACK(width_changed), NULL);
        }
        if (schema) g_settings_schema_unref(schema);
    }
    panel_width = fitting_width(size_prefs ? g_settings_get_int(size_prefs, "notification-center-width") : WIDTH);
}

/* Where a pointer is relative to the face: -1 or 1 on a side grip, 0 elsewhere inside, 2 outside. */
static int face_spot(GtkWidget *widget, GdkEvent *event) {
    GtkAllocation box;
    gtk_widget_get_allocation(face, &box);
    double ex, ey, rx, ry;
    gdk_event_get_coords(event, &ex, &ey);
    gdk_event_get_root_coords(event, &rx, &ry);
    int x, y;
    if (gdk_event_get_window(event) == gtk_widget_get_window(widget)) {
        gtk_widget_translate_coordinates(widget, face, (int)ex, (int)ey, &x, &y);
    } else {
        /* Xorg: the grab sends clicks on the shell's other windows, such as the wallpaper, here. */
        int ox, oy;
        gdk_window_get_origin(gtk_widget_get_window(widget), &ox, &oy);
        gtk_widget_translate_coordinates(widget, face, (int)rx - ox, (int)ry - oy, &x, &y);
    }
    if (y < 0 || y >= box.height) return 2;
    if (x >= -GRIP && x < GRIP) return -1;
    if (x > box.width - GRIP && x <= box.width + GRIP) return 1;
    return x >= 0 && x < box.width ? 0 : 2;
}

static gboolean panel_motion(GtkWidget *widget, GdkEventMotion *event, gpointer data) {
    (void)data;
    if (!face || panel_slide.closing) return FALSE;
    if (resizing) {
        int grown = (int)((event->x_root - resize_from) * 2 * (resizing > 0 ? 1 : -1));
        apply_width(resize_start + grown);
        return TRUE;
    }
    int spot = face_spot(widget, (GdkEvent *)event);
    GdkWindow *gdk = gtk_widget_get_window(widget);
    GdkCursor *cursor = spot == -1 || spot == 1 ? gdk_cursor_new_from_name(gtk_widget_get_display(widget), "ew-resize")
                                                : NULL;
    gdk_window_set_cursor(gdk, cursor);
    if (cursor) g_object_unref(cursor);
    return FALSE;
}

static gboolean panel_release(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget; (void)event; (void)data;
    if (!resizing) return FALSE;
    resizing = FALSE;
    if (size_prefs) g_settings_set_int(size_prefs, "notification-center-width", panel_width);
    return TRUE;
}

static gboolean outside_press(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)data;
    int spot = face_spot(widget, (GdkEvent *)event);
    if ((spot == -1 || spot == 1) && event->button == GDK_BUTTON_PRIMARY) {
        resizing = spot; /* the side being dragged */
        resize_from = event->x_root;
        resize_start = panel_width;
        return TRUE;
    }
    if (spot != 2) return FALSE;
    close_panel();
    return TRUE;
}

static gboolean panel_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget; (void)data;
    if (event->keyval != GDK_KEY_Escape) return FALSE;
    close_panel();
    return TRUE;
}

/* Without a compositor the window has no alpha: clip it to the panel's rounded rectangle. */
static void shape_flat(GtkWidget *widget, GtkAllocation *allocation, gpointer data) {
    (void)data;
    GdkWindow *gdk = gtk_widget_get_window(widget);
    if (!flat || !gdk) return;
    int w = allocation->width, h = allocation->height, radius = 12;
    cairo_region_t *region = cairo_region_create();
    for (int y = 0; y < h; y++) {
        int dy = MAX(0, radius - MIN(y + 1, h - y)), inset = 0;
        while ((radius - inset) * (radius - inset) + dy * dy > radius * radius) inset++;
        cairo_rectangle_int_t strip = {inset, y, w - 2 * inset, 1};
        cairo_region_union_rectangle(region, &strip);
    }
    gdk_window_shape_combine_region(gdk, region, 0, 0);
    cairo_region_destroy(region);
}

static gboolean grab_pointer(GtkWidget *widget, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(widget));
    if (gdk_seat_grab(seat, gtk_widget_get_window(widget), GDK_SEAT_CAPABILITY_ALL, TRUE, NULL, NULL, NULL, NULL)
        != GDK_GRAB_SUCCESS)
        g_warning("Notification center: could not grab the pointer; Escape or the clock closes it");
    /* Clicks on the shell's own windows (wallpaper, bar, dock) come here too, so they close the panel. */
    if (!gtk_widget_has_grab(widget)) gtk_grab_add(widget);
    return FALSE;
}

/* The list scrolls in whatever height the calendar and header leave above the dock. */
static void fit_list(GtkWidget *widget, GtkAllocation *box, gpointer data) {
    (void)widget; (void)data;
    if (!scroll || !panel_monitor) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(panel_monitor, &area);
    int fixed = box->height - gtk_widget_get_allocated_height(scroll);
    int room = MAX(150, area.height - BAR_HEIGHT - fg_dock_bottom_space(panel_monitor) - 24 - fixed);
    if (room != gtk_scrolled_window_get_max_content_height(GTK_SCROLLED_WINDOW(scroll)))
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), room);
}

/* Under the frosted sheet: the blurred wallpaper of this display, clipped to the sheet's rounded corners.
 * Runs before the box paints its tinted CSS background and the cards. */
static gboolean frost(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget), r = 16;
    cairo_save(cr);
    cairo_new_sub_path(cr);
    cairo_arc(cr, w - r, r, r, -G_PI / 2, 0);
    cairo_arc(cr, w - r, h - r, r, 0, G_PI / 2);
    cairo_arc(cr, r, h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, r, r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_clip(cr);
    fg_draw_overview_wallpaper(widget, cr, NULL);
    cairo_restore(cr);
    return FALSE;
}

static void open_panel(GtkWidget *button, GdkMonitor *monitor) {
    fg_status_panel_close(); /* the two top bar panels never stack */
    GdkDisplay *display = gdk_monitor_get_display(monitor);
    x11 = GDK_IS_X11_DISPLAY(display);
    GdkScreen *screen = gdk_display_get_default_screen(display);
    flat = x11 && !gdk_screen_is_composited(screen);
    seen_until = g_get_monotonic_time();
    update_indicators();
    refresh(NULL);
    panel_monitor = monitor;
    load_width();
    opener = g_object_ref(button);
    style(button, "fg-nc-open");
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);

    window = gtk_window_new(x11 ? GTK_WINDOW_POPUP : GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Stillo Notifications");
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (visual && !flat) gtk_widget_set_visual(window, visual);
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window), TRUE);
    gtk_widget_set_app_paintable(window, TRUE);
    style(window, "fg-surface");
    style(window, "fg-nc-window");
    if (flat) style(window, "fg-nc-flat");
    gboolean dark;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &dark, NULL);
    if (!dark) style(window, "fg-light");
    if (!x11) {
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-notifications");
        gtk_layer_set_monitor(GTK_WINDOW(window), monitor);
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; edge++)
            gtk_layer_set_anchor(GTK_WINDOW(window), edge, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), 0); /* stay inside the space the bar leaves */
    }
    gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK);
    g_signal_connect(window, "button-press-event", G_CALLBACK(outside_press), NULL);
    g_signal_connect(window, "button-release-event", G_CALLBACK(panel_release), NULL);
    g_signal_connect(window, "motion-notify-event", G_CALLBACK(panel_motion), NULL);
    g_signal_connect(window, "key-press-event", G_CALLBACK(panel_key), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(panel_destroyed), NULL);

    holder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_halign(holder, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(holder, GTK_ALIGN_START);
    gtk_container_add(GTK_CONTAINER(window), holder);
    face = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    style(face, "fg-nc");
    if (!flat) g_signal_connect(face, "draw", G_CALLBACK(frost), NULL);
    gtk_widget_set_size_request(face, panel_width, -1);
    if (!flat) {
        gtk_widget_set_margin_start(face, SHADOW);
        gtk_widget_set_margin_end(face, SHADOW);
    }
    gtk_box_pack_start(GTK_BOX(holder), face, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(face), calendar_card(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(face), dnd_card(), FALSE, FALSE, 0);
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    style(head, "fg-nc-heading");
    gtk_box_pack_start(GTK_BOX(face), head, FALSE, FALSE, 0);
    GtkWidget *title = gtk_label_new("Notifications");
    style(title, "fg-nc-title");
    gtk_box_pack_start(GTK_BOX(head), title, FALSE, FALSE, 0);
    count_label = gtk_label_new(NULL);
    style(count_label, "fg-nc-count");
    gtk_widget_set_valign(count_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(head), count_label, FALSE, FALSE, 0);
    clear_button = gtk_button_new_with_label("Clear All");
    gtk_button_set_relief(GTK_BUTTON(clear_button), GTK_RELIEF_NONE);
    style(clear_button, "fg-nc-pill");
    atk_object_set_name(gtk_widget_get_accessible(clear_button), "Clear all notifications");
    g_signal_connect(clear_button, "clicked", G_CALLBACK(clear_all), NULL);
    gtk_box_pack_end(GTK_BOX(head), clear_button, FALSE, FALSE, 0);

    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    style(scroll, "fg-nc-scroll");
    gtk_box_pack_start(GTK_BOX(face), scroll, FALSE, FALSE, 0);
    list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_add(GTK_CONTAINER(scroll), list_box);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 150);
    g_signal_connect(face, "size-allocate", G_CALLBACK(fit_list), NULL);
    rebuild_list();

    fg_panel_motion_init(&panel_slide, face, flat ? 0 : SHADOW);
    if (x11) {
        int width = panel_width + (flat ? 0 : 2 * SHADOW);
        gtk_window_move(GTK_WINDOW(window), area.x + (area.width - width) / 2,
                        area.y + BAR_HEIGHT + (flat ? 6 : -8));
        g_signal_connect(window, "size-allocate", G_CALLBACK(shape_flat), NULL);
        g_signal_connect(window, "map-event", G_CALLBACK(grab_pointer), NULL);
    }
    gtk_widget_show_all(window);
    if (!x11) catcher = fg_outside_catcher_new(monitor, close_panel);
    gtk_window_set_focus(GTK_WINDOW(window), NULL); /* no ring on the first button until Tab is used */
    gtk_widget_set_visible(count_label, notes->len > 0);
    gtk_widget_set_visible(clear_button, notes->len > 0);
    fg_panel_motion_set_open(&panel_slide, window, TRUE);
}

static void clock_clicked(GtkButton *button, gpointer data) {
    GdkMonitor *monitor = data;
    if (window && !panel_slide.closing) {
        close_panel();
        return;
    }
    if (window) {
        /* Clicked again while it was closing: open it back up from where it is. */
        if (panel_monitor == monitor) {
            if (!x11) {
                gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
                if (!catcher) catcher = fg_outside_catcher_new(monitor, close_panel);
            } else grab_pointer(window, NULL, NULL);
            fg_panel_motion_set_open(&panel_slide, window, TRUE);
            return;
        }
        gtk_widget_destroy(window);
    }
    open_panel(GTK_WIDGET(button), monitor);
}

void fg_notification_center_close(void) {
    if (window) gtk_widget_destroy(window);
}

const char fg_notification_css[] =
    /* The clock: one pill with the new-notification count and a moon while Do Not Disturb is on. */
    ".fg-surface button.fg-nc-clock {padding:2px 10px; border-radius:10px;}"
    ".fg-surface button.fg-nc-clock.fg-nc-open {background:alpha(@stillo_ink,0.14);}"
    ".fg-nc-badge {background:@stillo_accent; color:@stillo_on_accent; border-radius:9px; min-width:18px;"
    " min-height:18px; padding:0 5px; font-size:11px; font-weight:700;}"
    ".fg-nc-moon {color:@stillo_accent;}"
    /* The panel itself is transparent: floating cards with soft shadows, 10px rounding. */
    "window.fg-nc-window {background:transparent;}"
    ".fg-nc-panel, .fg-nc-card {background-color:alpha(@stillo_surface,0.90); color:@stillo_ink;"
    " border:1px solid alpha(@stillo_ink,0.09); border-radius:10px;"
    " box-shadow:0 1px 0 alpha(white,0.06) inset, 0 1px 3px alpha(black,0.22);}"
    ".fg-light .fg-nc-panel, .fg-light .fg-nc-card {background-color:alpha(@stillo_surface,0.86);"
    " box-shadow:0 1px 0 alpha(white,0.7) inset, 0 1px 3px alpha(black,0.10);}"
    /* The column itself is one frosted sheet: the blurred wallpaper is painted under it (frost()), tinted by
     * this background, so the headings between the cards read on any picture. */
    ".fg-nc {padding:10px; border-radius:16px; background-color:alpha(@stillo_bg,0.62);"
    " border:1px solid alpha(@stillo_ink,0.10);"
    " box-shadow:0 1px 0 alpha(white,0.06) inset, 0 18px 44px alpha(black,0.38), 0 2px 8px alpha(black,0.18);}"
    ".fg-light .fg-nc {background-color:alpha(@stillo_bg,0.66); box-shadow:0 1px 0 alpha(white,0.6) inset,"
    " 0 18px 44px alpha(black,0.22), 0 2px 8px alpha(black,0.10);}"
    ".fg-nc-panel {padding:14px 16px;}"
    ".fg-nc-dnd {padding:11px 14px;}"
    ".fg-nc-card {padding:11px 12px 12px 12px;}"
    ".fg-nc-card:hover {background-color:alpha(@stillo_surface,0.98); border-color:alpha(@stillo_ink,0.16);}"
    ".fg-nc-hit:focus > .fg-nc-card {border-color:@stillo_accent; box-shadow:0 0 0 3px alpha(@stillo_accent,0.3),"
    " 0 10px 26px alpha(black,0.22);}"
    ".fg-nc-critical {border-color:alpha(@stillo_danger,0.7);}"
    ".fg-nc-sheet {background-color:alpha(@stillo_surface,0.78); min-height:7px; border-radius:0 0 10px 10px;"
    " border:1px solid alpha(@stillo_ink,0.08); border-top:none; box-shadow:0 4px 10px alpha(black,0.18);}"
    ".fg-nc-sheet-back {background-color:alpha(@stillo_surface,0.62); min-height:6px;}"
    ".fg-nc-flat .fg-nc {background:@stillo_bg; padding:12px; border-radius:12px;}"
    ".fg-nc-flat .fg-nc-panel, .fg-nc-flat .fg-nc-card {box-shadow:none; background-color:@stillo_surface;}"
    /* Type. */
    ".fg-nc-weekday-title {font-size:12px; font-weight:600; color:@stillo_accent; letter-spacing:0.4px;}"
    ".fg-nc-date-title {font-size:20px; font-weight:700; letter-spacing:-0.4px;}"
    ".fg-surface button.fg-nc-nav-today image {-gtk-icon-transform:scale(0.55);}"
    ".fg-nc-month {font-size:13px; font-weight:600;}"
    ".fg-nc-weekday {font-size:10px; font-weight:700; color:@stillo_muted; padding:2px 0 4px;}"
    ".fg-nc-day {font-size:12px; min-height:28px; min-width:28px; margin:0 3px; border-radius:14px;"
    " font-feature-settings:'tnum';}"
    ".fg-nc-weekend {color:@stillo_muted;}"
    ".fg-surface button.fg-nc-day-button {padding:0; margin:0; min-height:0; min-width:0; border:none;"
    " background:none; box-shadow:none;}"
    ".fg-surface button.fg-nc-day-button:hover .fg-nc-day {background:alpha(@stillo_ink,0.08);}"
    ".fg-surface button.fg-nc-day-button:hover .fg-nc-today {background:@stillo_accent;}"
    ".fg-nc-chosen {box-shadow:inset 0 0 0 2px @stillo_accent;}"
    ".fg-nc-today.fg-nc-chosen {box-shadow:0 0 0 2px alpha(@stillo_accent,0.45);}"
    ".fg-nc-dot {min-width:4px; min-height:4px; border-radius:2px; background:@stillo_accent; margin-bottom:1px;}"
    ".fg-nc-day-list {padding-top:10px; margin-top:4px; border-top:1px solid alpha(@stillo_ink,0.08);}"
    ".fg-nc-day-heading {font-size:12px; font-weight:700; color:@stillo_muted; margin-bottom:2px;}"
    ".fg-nc-event {padding:2px 0;}"
    ".fg-nc-event-swatch {color:@stillo_accent; min-height:30px;}"
    ".fg-nc-no-events {padding:2px 0 4px;}"
    ".fg-nc-day-outside {color:alpha(@stillo_muted,0.45);}"
    ".fg-nc-today {background:@stillo_accent; color:@stillo_on_accent; font-weight:700;"
    " box-shadow:0 2px 6px alpha(@stillo_accent,0.45);}"
    ".fg-nc-title {font-size:15px; font-weight:700; color:@stillo_ink;}"
    ".fg-nc-heading {padding:4px 4px 0;}"
    ".fg-nc-count {font-size:11px; font-weight:700; color:@stillo_ink; background:alpha(@stillo_ink,0.12);"
    " border-radius:9px; padding:1px 7px;}"
    ".fg-nc-flat .fg-nc-title {color:@stillo_ink; text-shadow:none;}"
    ".fg-nc-flat .fg-nc-count {color:@stillo_ink; background:alpha(@stillo_ink,0.1);}"
    ".fg-nc-summary {font-size:13px; font-weight:600;}"
    ".fg-nc-body {font-size:12.5px; color:alpha(@stillo_ink,0.78);}"
    ".fg-nc-time, .fg-nc-muted, .fg-nc-more {font-size:11.5px; color:@stillo_muted;}"
    ".fg-nc-more {margin-top:3px; font-weight:600; color:@stillo_accent;}"
    ".fg-nc-group-header {padding:0 4px 6px;}"
    ".fg-nc-group-name {font-size:12px; font-weight:700; color:alpha(@stillo_ink,0.72);}"
    ".fg-nc-flat .fg-nc-group-name {color:@stillo_muted; text-shadow:none;}"
    /* Controls: translucent pills on the frosted sheet, accent on hover. */
    ".fg-surface button.fg-nc-pill {font-size:11.5px; font-weight:600; padding:2px 10px; border-radius:10px;"
    " background:alpha(@stillo_surface,0.72); color:@stillo_ink; box-shadow:0 1px 3px alpha(black,0.2);}"
    ".fg-surface button.fg-nc-pill:hover {background:@stillo_accent; color:@stillo_on_accent;}"
    ".fg-surface button.fg-nc-group-clear, .fg-surface button.fg-nc-dismiss {min-width:20px; min-height:20px;"
    " padding:0; border-radius:10px; background:alpha(@stillo_surface,0.72); color:@stillo_ink;"
    " box-shadow:0 1px 3px alpha(black,0.2);}"
    ".fg-surface button.fg-nc-dismiss {background:alpha(@stillo_ink,0.10); box-shadow:none;}"
    ".fg-surface button.fg-nc-group-clear:hover, .fg-surface button.fg-nc-dismiss:hover"
    " {background:@stillo_danger; color:white;}"
    ".fg-surface button.fg-nc-group-more {min-width:20px; min-height:20px; padding:0; border-radius:10px;"
    " background:alpha(@stillo_surface,0.72); color:@stillo_ink; box-shadow:0 1px 3px alpha(black,0.2);"
    " margin-right:6px;}"
    ".fg-surface button.fg-nc-group-more:hover, .fg-surface button.fg-nc-group-more:checked"
    " {background:@stillo_accent; color:@stillo_on_accent;}"
    ".fg-nc-quiet {color:@stillo_muted; margin-left:2px;}"
    /* An app's options: pills under its name, like the header's own. */
    ".fg-nc-options {padding:0 4px 8px;}"
    ".fg-surface button.fg-nc-option {font-size:11.5px; font-weight:600; padding:3px 10px; border-radius:11px;"
    " background:alpha(@stillo_surface,0.72); color:@stillo_ink; box-shadow:0 1px 3px alpha(black,0.2);}"
    ".fg-surface button.fg-nc-option:hover {background:@stillo_accent; color:@stillo_on_accent;}"
    ".fg-surface button.fg-nc-nav {min-width:26px; min-height:26px; padding:0; border-radius:13px;}"
    ".fg-surface button.fg-nc-nav:hover {background:alpha(@stillo_accent,0.16); color:@stillo_accent;}"
    ".fg-nc-dnd-icon {color:@stillo_muted; background:alpha(@stillo_ink,0.08); border-radius:15px;"
    " min-width:30px; min-height:30px;}"
    ".fg-nc-dnd-on .fg-nc-dnd-icon {color:@stillo_on_accent; background:#5e5ce6;}"
    ".fg-nc switch {border-radius:14px; min-height:22px;}"
    ".fg-nc switch slider {border-radius:12px; min-width:22px; min-height:22px;}"
    ".fg-nc-empty {padding:26px 0 22px; background-color:alpha(@stillo_surface,0.72); border-radius:10px;"
    " border:1px solid alpha(@stillo_ink,0.07);}"
    ".fg-nc-empty image {color:@stillo_muted;}"
    ".fg-nc-empty-title {font-size:13px; font-weight:600;}"
    ".fg-nc-scroll, .fg-nc-scroll viewport {background:transparent; border:none;}"
    ".fg-nc-scroll undershoot.top, .fg-nc-scroll undershoot.bottom {background:none;}";

static void app_choices_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    if (window && !panel_slide.closing) rebuild_list();
}

GtkWidget *fg_notification_center_button(GdkMonitor *monitor, GtkWidget *clock) {
    if (!indicators) {
        indicators = g_ptr_array_new();
        notes = g_ptr_array_new_with_free_func(note_free);
        expanded = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        app_icons = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_object_unref);
        app_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        app_prefs = fg_note_apps_settings();
        if (app_prefs)
            g_signal_connect(app_prefs, "changed::notification-apps", G_CALLBACK(app_choices_changed), NULL);
        seen_until = g_get_monotonic_time();
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (bus) {
            g_dbus_connection_signal_subscribe(bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                DUNST_PATH, DUNST_CMD, G_DBUS_SIGNAL_FLAGS_NONE, dunst_signal, NULL, NULL);
            g_dbus_connection_signal_subscribe(bus, NULL, DUNST, "NotificationClosed", DUNST_PATH, NULL,
                G_DBUS_SIGNAL_FLAGS_NONE, dunst_signal, NULL, NULL);
            g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
                "NameOwnerChanged", "/org/freedesktop/DBus", DUNST, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed, NULL, NULL);
        }
        watch_handled();
        watch_read();
        refresh_soon();
        fg_calendar_events_init(events_changed);
    }
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    style(button, "fg-nc-clock");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    gtk_container_add(GTK_CONTAINER(button), row);
    GtkWidget *moon = gtk_image_new_from_icon_name("weather-clear-night-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(moon), 14);
    style(moon, "fg-nc-moon");
    gtk_widget_set_no_show_all(moon, TRUE);
    gtk_box_pack_start(GTK_BOX(row), moon, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), clock, FALSE, FALSE, 0);
    GtkWidget *badge = gtk_label_new(NULL);
    style(badge, "fg-nc-badge");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    gtk_widget_set_no_show_all(badge, TRUE);
    gtk_box_pack_start(GTK_BOX(row), badge, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(button), "fg-badge", badge);
    g_object_set_data(G_OBJECT(button), "fg-moon", moon);
    g_signal_connect(button, "clicked", G_CALLBACK(clock_clicked), monitor);
    g_ptr_array_add(indicators, button);
    g_signal_connect_swapped(button, "destroy", G_CALLBACK(g_ptr_array_remove), indicators);
    update_indicators();
    return button;
}
