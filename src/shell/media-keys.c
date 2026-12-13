/* The media keys: Play, Pause, Next, Previous and Stop on a keyboard, and the buttons of a Bluetooth headset,
 * which BlueZ turns into the same keys (the "<headset> (AVRCP)" input device). Without this nothing listened
 * for them unless the optional Media Controls plugin was on, so they only reached the focused window.
 *
 * The shell publishes the keys next to the plugin shortcuts (plugin-shortcuts.c), so the window manager or
 * compositor grabs them on both backends and announces presses with org.stillo.Shell.PluginShortcut. A plugin
 * that binds the same key keeps it. A press goes to one MPRIS player: the one playing, or else the one that
 * played last, as in GNOME. Play toggles; Pause only pauses, so a headset that pauses when taken off never
 * starts music. */
#include "shell.h"

#define MPRIS_PREFIX "org.mpris.MediaPlayer2."
#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER "org.mpris.MediaPlayer2.Player"

static const struct {
    const char *action, *binding, *method;
} keys[] = {
    {"play-pause", "XF86AudioPlay", "PlayPause"},
    {"pause", "XF86AudioPause", "Pause"},
    {"next", "XF86AudioNext", "Next"},
    {"previous", "XF86AudioPrev", "Previous"},
    {"stop", "XF86AudioStop", "Stop"},
};

typedef struct {
    char *name;    /* well-known name */
    char *owner;   /* unique name, which signals come from */
    gboolean playing;
    guint64 used;  /* larger played more recently */
} Player;

static GDBusConnection *bus;
static GPtrArray *players;
static guint64 counter;

static void player_free(gpointer data) {
    Player *p = data;
    g_free(p->name);
    g_free(p->owner);
    g_free(p);
}

static Player *find(const char *name, gboolean by_owner) {
    for (guint i = 0; players && i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (g_strcmp0(by_owner ? p->owner : p->name, name) == 0) return p;
    }
    return NULL;
}

static void set_status(Player *p, const char *status) {
    gboolean playing = g_strcmp0(status, "Playing") == 0;
    if (playing && !p->playing) p->used = ++counter;
    p->playing = playing;
}

static void got_status(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    Player *p = find(name, FALSE);
    if (p && reply) {
        g_autoptr(GVariant) value = NULL;
        g_variant_get(reply, "(v)", &value);
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) set_status(p, g_variant_get_string(value, NULL));
    }
    g_free(name);
}

static void add_player(const char *name, const char *owner) {
    /* playerctld re-exports the other players: counting it would send each press twice. */
    if (!g_str_has_prefix(name, MPRIS_PREFIX) || g_str_equal(name, MPRIS_PREFIX "playerctld")) return;
    Player *p = find(name, FALSE);
    if (!p) {
        p = g_new0(Player, 1);
        p->name = g_strdup(name);
        p->used = ++counter;
        g_ptr_array_add(players, p);
    }
    g_free(p->owner);
    p->owner = g_strdup(owner);
    g_dbus_connection_call(bus, name, MPRIS_PATH, "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)", MPRIS_PLAYER, "PlaybackStatus"), G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, got_status, g_strdup(name));
}

static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old, *now;
    g_variant_get(params, "(&s&s&s)", &name, &old, &now);
    if (!g_str_has_prefix(name, MPRIS_PREFIX)) return;
    if (*now) add_player(name, now);
    else {
        Player *p = find(name, FALSE);
        if (p) g_ptr_array_remove(players, p);
    }
}

static void properties_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                               const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)path; (void)iface; (void)signal; (void)data;
    const char *interface;
    g_autoptr(GVariant) changed = NULL;
    g_autoptr(GVariant) invalidated = NULL;
    g_variant_get(params, "(&s@a{sv}@as)", &interface, &changed, &invalidated);
    if (!g_str_equal(interface, MPRIS_PLAYER)) return;
    Player *p = find(sender, TRUE);
    const char *status;
    if (p && g_variant_lookup(changed, "PlaybackStatus", "&s", &status)) set_status(p, status);
}

static void listed(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariantIter) names = NULL;
    const char *name;
    g_variant_get(reply, "(as)", &names);
    while (g_variant_iter_next(names, "&s", &name)) {
        if (!g_str_has_prefix(name, MPRIS_PREFIX)) continue;
        g_autoptr(GVariant) owner = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", name), G_VARIANT_TYPE("(s)"),
            G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
        if (owner) {
            const char *unique;
            g_variant_get(owner, "(&s)", &unique);
            add_player(name, unique);
        }
    }
}

/* The player a key controls: the one playing that started last, or else the one used last. */
static Player *target(void) {
    Player *best = NULL;
    for (guint i = 0; players && i < players->len; i++) {
        Player *p = g_ptr_array_index(players, i);
        if (!best || (p->playing && !best->playing) || (p->playing == best->playing && p->used > best->used))
            best = p;
    }
    return best;
}

const char *fg_media_keys_prefix(void) {
    return "org.stillo.Shell.media/";
}

void fg_media_keys_publish(GVariantBuilder *active, GPtrArray *taken) {
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
        guint key = 0;
        GdkModifierType mods = 0;
        gtk_accelerator_parse(keys[i].binding, &key, &mods);
        gboolean claimed = FALSE;
        for (guint n = 0; taken && n < taken->len; n += 2)
            claimed |= GPOINTER_TO_UINT(g_ptr_array_index(taken, n)) == key &&
                       GPOINTER_TO_UINT(g_ptr_array_index(taken, n + 1)) == (guint)mods;
        if (claimed) continue;
        g_autofree char *id = g_strconcat(fg_media_keys_prefix(), keys[i].action, NULL);
        g_variant_builder_add(active, "{ss}", id, keys[i].binding);
    }
}

static void sent(GObject *source, GAsyncResult *result, gpointer data) {
    char *what = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply) g_message("Stillo media keys: %s failed: %s", what, error->message);
    g_free(what);
}

void fg_media_keys_press(const char *action) {
    const char *method = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++)
        if (g_str_equal(keys[i].action, action)) method = keys[i].method;
    Player *p = method && bus ? target() : NULL;
    if (!p) return;
    g_message("Stillo media keys: %s to %s", method, p->name);
    if (g_str_equal(method, "PlayPause") || g_str_equal(method, "Next") || g_str_equal(method, "Previous"))
        p->used = ++counter;
    g_dbus_connection_call(bus, p->name, MPRIS_PATH, MPRIS_PLAYER, method, NULL, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                           2000, NULL, sent, g_strdup_printf("%s on %s", method, p->name));
}

void fg_media_keys_init(GDBusConnection *connection) {
    if (bus || !connection) return;
    bus = g_object_ref(connection);
    players = g_ptr_array_new_with_free_func(player_free);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", "org.mpris.MediaPlayer2", G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, owner_changed, NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged", MPRIS_PATH,
        MPRIS_PLAYER, G_DBUS_SIGNAL_FLAGS_NONE, properties_changed, NULL, NULL);
    g_dbus_connection_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames",
                           NULL, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, listed, NULL);
}
