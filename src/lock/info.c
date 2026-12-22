/* What the lock screen shows besides the clock: the player that is playing (MPRIS), notifications that
 * arrive while the session is locked, the battery (UPower) and the network (NetworkManager). Everything
 * is read from D-Bus; nothing here can unlock the session. */
#include "lock.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gdk/gdk.h>
#include <gio/gio.h>
#include <pango/pango.h>
#include <string.h>

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER "org.mpris.MediaPlayer2.Player"
#define MAX_NOTES 30

static void (*changed)(void);
static GDBusConnection *session, *system_bus;

static void notify_changed(void) {
    if (changed) changed();
}

/* ---- media ---- */

typedef struct {
    char *name;  /* well-known name, org.mpris.MediaPlayer2.x */
    char *owner; /* unique name */
    char *identity, *title, *artist, *art_url, *status;
    bool can_previous, can_next;
    gint64 touched;
    cairo_surface_t *art;
    char *art_loaded;
} Player;

static GPtrArray *players; /* of Player */
static FgMedia media;

static void player_free(gpointer data) {
    Player *p = data;
    g_free(p->name); g_free(p->owner); g_free(p->identity); g_free(p->title); g_free(p->artist);
    g_free(p->art_url); g_free(p->status); g_free(p->art_loaded);
    if (p->art) cairo_surface_destroy(p->art);
    g_free(p);
}

static Player *player_named(const char *name) {
    for (guint i = 0; i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (g_strcmp0(p->name, name) == 0) return p;
    }
    return NULL;
}

static Player *player_owned(const char *owner) {
    for (guint i = 0; i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (g_strcmp0(p->owner, owner) == 0) return p;
    }
    return NULL;
}

/* Album art from a local file only: the lock screen fetches nothing from the network. */
static void load_art(Player *p) {
    if (g_strcmp0(p->art_url, p->art_loaded) == 0) return;
    g_free(p->art_loaded);
    p->art_loaded = g_strdup(p->art_url);
    if (p->art) cairo_surface_destroy(p->art);
    p->art = NULL;
    if (!p->art_url || !g_str_has_prefix(p->art_url, "file://")) return;
    g_autofree char *path = g_filename_from_uri(p->art_url, NULL, NULL);
    if (!path) return;
    g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file_at_scale(path, 192, 192, TRUE, NULL);
    if (pixbuf) p->art = fg_ui_surface_from_pixbuf(pixbuf);
}

static void choose_player(void) {
    Player *best = NULL;
    for (guint i = 0; i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (!p->title || !*p->title) continue;
        bool playing = g_strcmp0(p->status, "Playing") == 0;
        bool paused = g_strcmp0(p->status, "Paused") == 0;
        if (!playing && !paused) continue;
        if (!best) { best = p; continue; }
        bool best_playing = g_strcmp0(best->status, "Playing") == 0;
        if ((playing && !best_playing) || (playing == best_playing && p->touched > best->touched)) best = p;
    }
    media.title = best ? best->title : NULL;
    if (best) {
        load_art(best);
        media.artist = best->artist;
        media.player = best->identity;
        media.playing = g_strcmp0(best->status, "Playing") == 0;
        media.can_previous = best->can_previous;
        media.can_next = best->can_next;
        media.art = best->art;
    }
}

static void apply_properties(Player *p, GVariant *properties) {
    GVariantIter iter;
    const char *key;
    GVariant *value;
    g_variant_iter_init(&iter, properties);
    while (g_variant_iter_next(&iter, "{&sv}", &key, &value)) {
        if (g_str_equal(key, "PlaybackStatus") && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
            g_free(p->status);
            p->status = g_variant_dup_string(value, NULL);
        } else if (g_str_equal(key, "CanGoNext") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            p->can_next = g_variant_get_boolean(value);
        } else if (g_str_equal(key, "CanGoPrevious") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            p->can_previous = g_variant_get_boolean(value);
        } else if (g_str_equal(key, "Metadata") && g_variant_is_of_type(value, G_VARIANT_TYPE_VARDICT)) {
            const char *title = NULL, *art = NULL;
            g_variant_lookup(value, "xesam:title", "&s", &title);
            g_variant_lookup(value, "mpris:artUrl", "&s", &art);
            g_free(p->title);
            p->title = g_strdup(title);
            g_free(p->art_url);
            p->art_url = g_strdup(art);
            g_free(p->artist);
            p->artist = NULL;
            g_autoptr(GVariant) artists = g_variant_lookup_value(value, "xesam:artist", G_VARIANT_TYPE_STRING_ARRAY);
            if (artists) {
                g_autofree const char **list = g_variant_get_strv(artists, NULL);
                if (list && list[0]) p->artist = g_strjoinv(", ", (char **)list);
            }
        }
        g_variant_unref(value);
    }
    p->touched = g_get_monotonic_time();
    choose_player();
    notify_changed();
}

static void got_player(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    Player *p = player_named(name);
    g_free(name);
    if (!reply || !p) return;
    g_autoptr(GVariant) properties = g_variant_get_child_value(reply, 0);
    apply_properties(p, properties);
}

static void got_identity(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    Player *p = player_named(name);
    g_free(name);
    if (!reply || !p) return;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
        g_free(p->identity);
        p->identity = g_variant_dup_string(value, NULL);
        choose_player();
        notify_changed();
    }
}

static void add_player(const char *name, const char *owner) {
    Player *p = player_named(name);
    if (!p) {
        p = g_new0(Player, 1);
        p->name = g_strdup(name);
        g_ptr_array_add(players, p);
    }
    g_free(p->owner);
    p->owner = g_strdup(owner);
    g_dbus_connection_call(session, name, MPRIS_PATH, "org.freedesktop.DBus.Properties", "GetAll",
                           g_variant_new("(s)", MPRIS_PLAYER), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE,
                           2000, NULL, got_player, g_strdup(name));
    g_dbus_connection_call(session, name, MPRIS_PATH, "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", "org.mpris.MediaPlayer2", "Identity"), G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NONE, 2000, NULL, got_identity, g_strdup(name));
}

static void got_owner(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) {
        const char *owner;
        g_variant_get(reply, "(&s)", &owner);
        add_player(name, owner);
    }
    g_free(name);
}

static void got_names(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariantIter) iter = NULL;
    const char *name;
    g_variant_get(reply, "(as)", &iter);
    while (g_variant_iter_next(iter, "&s", &name)) {
        if (!g_str_has_prefix(name, MPRIS_PREFIX)) continue;
        g_dbus_connection_call(session, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "GetNameOwner", g_variant_new("(s)", name), G_VARIANT_TYPE("(s)"),
                               G_DBUS_CALL_FLAGS_NONE, 2000, NULL, got_owner, g_strdup(name));
    }
}

static void owner_changed(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!g_str_has_prefix(name, MPRIS_PREFIX)) return;
    if (*new_owner) {
        add_player(name, new_owner);
        return;
    }
    Player *p = player_named(name);
    if (p) {
        g_ptr_array_remove(players, p);
        choose_player();
        notify_changed();
    }
}

static void player_changed(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)path; (void)iface; (void)signal; (void)data;
    Player *p = player_owned(sender);
    const char *interface;
    g_autoptr(GVariant) properties = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &interface, &properties, NULL);
    if (p && g_str_equal(interface, MPRIS_PLAYER)) apply_properties(p, properties);
}

const FgMedia *fg_info_media(void) {
    return media.title ? &media : NULL;
}

void fg_info_media_action(const char *method) {
    Player *chosen = NULL;
    for (guint i = 0; i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (media.title && p->title == media.title) chosen = p;
    }
    if (!chosen) return;
    g_dbus_connection_call(session, chosen->name, MPRIS_PATH, MPRIS_PLAYER, method, NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
}

/* ---- notifications ---- */

/* A monitor connection sees every Notify call on the session bus while the screen is locked. The
 * notification still reaches the notification service as usual; this only lists it. */
static GPtrArray *notes; /* of FgNote */

static void note_free(gpointer data) {
    FgNote *n = data;
    g_free(n->app); g_free(n->summary); g_free(n->body); g_free(n->icon); g_free(n->entry);
    g_free(n);
}

static char *plain(const char *text) {
    char *out = NULL;
    if (text && pango_parse_markup(text, -1, 0, NULL, &out, NULL, NULL)) return out;
    return g_strdup(text ? text : "");
}

static gboolean add_note(gpointer data) {
    FgNote *n = data;
    g_ptr_array_add(notes, n);
    while (notes->len > MAX_NOTES) g_ptr_array_remove_index(notes, 0);
    notify_changed();
    return G_SOURCE_REMOVE;
}

/* Runs on GDBus's worker thread: copy what is needed and hand it to the main loop. */
static GDBusMessage *monitor_filter(GDBusConnection *bus, GDBusMessage *message, gboolean incoming, gpointer data) {
    (void)bus; (void)data;
    if (!incoming || g_dbus_message_get_message_type(message) != G_DBUS_MESSAGE_TYPE_METHOD_CALL ||
        g_strcmp0(g_dbus_message_get_member(message), "Notify") != 0 ||
        g_strcmp0(g_dbus_message_get_interface(message), "org.freedesktop.Notifications") != 0)
        return message; /* such as the reply to BecomeMonitor */
    /* Observed calls are dropped here: a monitor must never answer them. */
    GVariant *body = g_dbus_message_get_body(message);
    if (body && g_variant_is_of_type(body, G_VARIANT_TYPE("(susssasa{sv}i)"))) {
        const char *app, *icon, *summary, *text;
        guint32 replaces;
        g_autoptr(GVariant) hints = NULL;
        g_variant_get(body, "(&su&s&s&s^a&s@a{sv}i)", &app, &replaces, &icon, &summary, &text, NULL, &hints, NULL);
        gboolean transient = FALSE;
        g_variant_lookup(hints, "transient", "b", &transient);
        if (!transient && (*summary || *text)) {
            FgNote *n = g_new0(FgNote, 1);
            n->app = g_strdup(*app ? app : "Notification");
            n->summary = plain(summary);
            n->body = plain(text);
            n->icon = g_strdup(icon);
            const char *entry = NULL;
            g_variant_lookup(hints, "desktop-entry", "&s", &entry);
            n->entry = g_strdup(entry ? entry : "");
            n->time = g_get_real_time();
            g_idle_add(add_note, n);
        }
    }
    g_object_unref(message);
    return NULL;
}

static gboolean watch_notifications(gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autofree char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!address) return G_SOURCE_REMOVE;
    GDBusConnection *monitor = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    if (!monitor) {
        g_message("Lock screen notifications are unavailable: %s", error->message);
        return G_SOURCE_REMOVE;
    }
    g_dbus_connection_add_filter(monitor, monitor_filter, NULL, NULL);
    const char *rules[] = {"type='method_call',interface='org.freedesktop.Notifications',member='Notify'", NULL};
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(monitor, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus.Monitoring", "BecomeMonitor", g_variant_new("(^asu)", rules, 0u), NULL,
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    if (!reply) {
        g_message("Lock screen notifications are unavailable: %s", error->message);
        g_object_unref(monitor);
    }
    /* On success the connection stays open for the life of the lock. */
    return G_SOURCE_REMOVE;
}

GPtrArray *fg_info_notes(void) {
    return notes;
}

/* ---- battery and network ---- */

static int battery = -1, network = -1 /* unknown until NetworkManager answers */, wifi_strength;
static bool charging;

static void got_battery(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariant) properties = g_variant_get_child_value(reply, 0);
    guint32 type = 0, state = 0;
    gboolean present = FALSE;
    double percent = 0;
    g_variant_lookup(properties, "Type", "u", &type);
    g_variant_lookup(properties, "IsPresent", "b", &present);
    g_variant_lookup(properties, "Percentage", "d", &percent);
    g_variant_lookup(properties, "State", "u", &state);
    battery = present && type == 2 ? (int)(percent + 0.5) : -1;
    charging = state == 1 || state == 4 || state == 5;
    notify_changed();
}

static void read_battery(void) {
    g_dbus_connection_call(system_bus, "org.freedesktop.UPower", "/org/freedesktop/UPower/devices/DisplayDevice",
                           "org.freedesktop.DBus.Properties", "GetAll",
                           g_variant_new("(s)", "org.freedesktop.UPower.Device"), G_VARIANT_TYPE("(a{sv})"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL, got_battery, NULL);
}

static void got_strength(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_BYTE)) wifi_strength = g_variant_get_byte(value);
    notify_changed();
}

static void got_access_point(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_OBJECT_PATH)) return;
    const char *ap = g_variant_get_string(value, NULL);
    if (g_str_equal(ap, "/")) return;
    g_dbus_connection_call(system_bus, "org.freedesktop.NetworkManager", ap, "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", "org.freedesktop.NetworkManager.AccessPoint", "Strength"),
                           G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, got_strength, NULL);
}

static void got_network(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariant) properties = g_variant_get_child_value(reply, 0);
    guint32 state = 0;
    const char *type = "", *primary = "/";
    g_variant_lookup(properties, "State", "u", &state);
    g_variant_lookup(properties, "PrimaryConnectionType", "&s", &type);
    g_variant_lookup(properties, "PrimaryConnection", "&o", &primary);
    if (state < 50) network = FG_NET_NONE;
    else if (g_str_equal(type, "802-11-wireless")) network = FG_NET_WIFI;
    else if (g_str_equal(type, "802-3-ethernet")) network = FG_NET_WIRED;
    else network = FG_NET_OTHER;
    if (network == FG_NET_WIFI && !g_str_equal(primary, "/"))
        g_dbus_connection_call(system_bus, "org.freedesktop.NetworkManager", primary,
                               "org.freedesktop.DBus.Properties", "Get",
                               g_variant_new("(ss)", "org.freedesktop.NetworkManager.Connection.Active", "SpecificObject"),
                               G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, got_access_point, NULL);
    notify_changed();
}

static void read_network(void) {
    g_dbus_connection_call(system_bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
                           "org.freedesktop.DBus.Properties", "GetAll",
                           g_variant_new("(s)", "org.freedesktop.NetworkManager"), G_VARIANT_TYPE("(a{sv})"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL, got_network, NULL);
}

static void system_changed(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)iface; (void)signal; (void)parameters; (void)data;
    if (g_str_has_prefix(path, "/org/freedesktop/UPower")) read_battery();
    else read_network();
}

static gboolean poll_system(gpointer data) {
    (void)data;
    read_battery();
    read_network();
    return G_SOURCE_CONTINUE;
}

int fg_info_battery(bool *is_charging) {
    if (is_charging) *is_charging = charging;
    return battery;
}

int fg_info_network(int *strength) {
    if (strength) *strength = wifi_strength;
    return network;
}

void fg_info_init(void (*on_change)(void)) {
    changed = on_change;
    players = g_ptr_array_new_with_free_func(player_free);
    notes = g_ptr_array_new_with_free_func(note_free);
    session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (session) {
        g_dbus_connection_signal_subscribe(session, "org.freedesktop.DBus", "org.freedesktop.DBus",
            "NameOwnerChanged", "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed, NULL, NULL);
        g_dbus_connection_signal_subscribe(session, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            MPRIS_PATH, MPRIS_PLAYER, G_DBUS_SIGNAL_FLAGS_NONE, player_changed, NULL, NULL);
        g_dbus_connection_call(session, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "ListNames", NULL, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL,
                               got_names, NULL);
        g_idle_add(watch_notifications, NULL);
    }
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (system_bus) {
        g_dbus_connection_signal_subscribe(system_bus, "org.freedesktop.UPower", "org.freedesktop.DBus.Properties",
            "PropertiesChanged", "/org/freedesktop/UPower/devices/DisplayDevice", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            system_changed, NULL, NULL);
        g_dbus_connection_signal_subscribe(system_bus, "org.freedesktop.NetworkManager",
            "org.freedesktop.DBus.Properties", "PropertiesChanged", "/org/freedesktop/NetworkManager", NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, system_changed, NULL, NULL);
        poll_system(NULL);
        g_timeout_add_seconds(30, poll_system, NULL);
    }
}
