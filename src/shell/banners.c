/* Notification banners: dunst draws them, the shell writes how long they stay, where they appear and how
 * they look. dunst uses only the first dunst/dunstrc it finds in XDG_CONFIG_DIRS, plus that file's drop-ins,
 * and stillo-core puts ~/.config/stillo/notifications first. So the shell copies Stillo's system dunstrc
 * there and adds a drop-in from Settings > Notifications, following light and dark mode, then asks dunst to
 * reload (dunst 1.10 and later; older ones read it at their next start). */
#include "shell.h"

#include <glib/gstdio.h>

static GSettings *prefs;
static gboolean light, ready;
static guint pending;

typedef struct {
    const char *background, *foreground, *frame, *muted, *accent;
} Palette;

static const Palette dark = {"#2c2c2ef5", "#f2f2f7", "#48484a", "#aeaeb2", "#0a84ff"};
static const Palette bright = {"#fbfbfdf5", "#1c1c1e", "#d1d1d6", "#6e6e73", "#007aff"};

/* The system dunstrc: the first one in XDG_CONFIG_DIRS that is not the generated copy. */
static char *system_dunstrc(const char *own) {
    const char *const *dirs = g_get_system_config_dirs();
    for (int i = 0; dirs[i]; i++) {
        if (g_str_equal(dirs[i], own)) continue;
        char *path = g_build_filename(dirs[i], "dunst", "dunstrc", NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) return path;
        g_free(path);
    }
    return NULL;
}

static void write_style(GString *out, const char *style, const Palette *p) {
    gboolean compact = g_str_equal(style, "compact"), accent = g_str_equal(style, "accent"),
             minimal = g_str_equal(style, "minimal");
    g_string_append_printf(out,
        "    corner_radius = %d\n"
        "    frame_width = %d\n"
        "    frame_color = \"%s\"\n"
        "    highlight = \"%s\"\n"
        "    separator_color = frame\n"
        "    font = Inter %s\n"
        "    padding = %d\n"
        "    horizontal_padding = %d\n"
        "    width = (%s)\n"
        "    gap_size = %d\n"
        "    icon_position = %s\n"
        "    max_icon_size = %d\n"
        "    alignment = %s\n"
        "    word_wrap = %s\n"
        "    ellipsize = end\n"
        "    format = \"%s\"\n",
        compact ? 10 : minimal ? 18 : accent ? 14 : 12,
        accent ? 2 : 1,
        accent ? p->accent : p->frame,
        p->accent,
        compact ? "9.5" : "10",
        compact ? 8 : minimal ? 11 : 13,
        compact ? 12 : minimal ? 20 : 16,
        compact ? "240, 330" : minimal ? "200, 340" : "280, 370",
        compact ? 6 : 8,
        minimal ? "off" : "left",
        compact ? 22 : 36,
        minimal ? "center" : "left",
        compact ? "no" : "yes",
        compact ? "<b>%s</b>  %b" : minimal ? "<b>%s</b>\\n%b" : "<b>%s</b>\\n%b");
}

static void write_config(void) {
    char *dir = g_build_filename(g_get_user_config_dir(), "stillo", "notifications", NULL);
    char *drop_dir = g_build_filename(dir, "dunst", "dunstrc.d", NULL);
    g_mkdir_with_parents(drop_dir, 0755);
    char *base = g_build_filename(dir, "dunst", "dunstrc", NULL);
    char *system = system_dunstrc(dir);
    char *text = NULL;
    if (system && g_file_get_contents(system, &text, NULL, NULL)) {
        char *copy = g_strconcat("# Copied by stillo-shell from ", system, " at every sign-in; edits here are replaced.\n",
                                 text, NULL);
        g_file_set_contents(base, copy, -1, NULL);
        g_free(copy);
    }
    g_free(text);

    char *style = g_settings_get_string(prefs, "notification-style");
    char *position = g_settings_get_string(prefs, "notification-position");
    int seconds = g_settings_get_int(prefs, "notification-timeout");
    gboolean sticky = g_settings_get_boolean(prefs, "notification-critical-sticky");
    const Palette *p = light ? &bright : &dark;
    gboolean bottom = g_str_has_prefix(position, "bottom");
    /* Clear of the 36px top bar, or of the dock at the bottom. */
    int below = bottom ? 84 : 44;
    GString *out = g_string_new("# Written by stillo-shell from Settings > Notifications; edits here are replaced.\n");
    g_string_append_printf(out, "[global]\n    origin = %s\n    offset = %dx%d\n    sticky_history = no\n",
                           position, g_str_has_suffix(position, "center") ? 0 : 14, below);
    write_style(out, style, p);
        for (int u = 0; u < 3; u++) {
        const char *urgency = (const char *[]){"low", "normal", "critical"}[u];
        gboolean critical = u == 2;
        g_string_append_printf(out,
            "\n[urgency_%s]\n    background = \"%s\"\n    foreground = \"%s\"\n",
            urgency, critical && !light ? "#3a2a2cf5" : p->background, p->foreground);
        if (critical) g_string_append(out, "    frame_color = \"#ff453a\"\n");
        /* override_dbus_timeout (dunst 1.10+) also wins over a sender that asks to stay forever. */
        int keep = critical && sticky ? 0 : seconds;
        g_string_append_printf(out, "\n[stillo-timeout-%s]\n    msg_urgency = %s\n    timeout = %d\n"
                               "    override_dbus_timeout = %d\n", urgency, urgency, keep, keep);
    }
    char *drop = g_build_filename(drop_dir, "50-stillo-banners.conf", NULL);
    GError *error = NULL;
    if (!g_file_set_contents(drop, out->str, -1, &error)) {
        g_warning("Notification banners: %s", error->message);
        g_clear_error(&error);
    }
    char *argv[] = {"dunstctl", "reload", NULL};
    /* Only when dunst runs: a reload must not start it. Older dunst without reload reads this at its next start. */
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GVariant *owner = bus ? g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", "org.freedesktop.Notifications"),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL) : NULL;
    gboolean running = FALSE;
    if (owner) {
        g_variant_get(owner, "(b)", &running);
        g_variant_unref(owner);
    }
    g_clear_object(&bus);
    if (running) g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                               G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
    g_string_free(out, TRUE);
    g_free(drop);
    g_free(style);
    g_free(position);
    g_free(system);
    g_free(base);
    g_free(drop_dir);
    g_free(dir);
}

static gboolean write_now(gpointer data) {
    (void)data;
    pending = 0;
    write_config();
    return G_SOURCE_REMOVE;
}

static void write_soon(void) {
    if (!ready) return;
    if (pending) g_source_remove(pending);
    pending = g_timeout_add(150, write_now, NULL);
}

static void changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)data;
    if (g_str_has_prefix(key, "notification-")) write_soon();
}

void fg_banners_set_light(gboolean is_light) {
    if (ready && light == is_light) return;
    light = is_light;
    write_soon();
}

void fg_banners_init(gboolean is_light) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    gboolean usable = schema && g_settings_schema_has_key(schema, "notification-style");
    if (schema) g_settings_schema_unref(schema);
    if (!usable) return;
    prefs = g_settings_new("org.stillo.desktop");
    g_signal_connect(prefs, "changed", G_CALLBACK(changed), NULL);
    light = is_light;
    ready = TRUE;
    write_config();
}
