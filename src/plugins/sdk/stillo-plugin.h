/* Stillo plugin settings for C plugins: the same settings the Python and JavaScript helpers read.
 *
 * Settings > Plugins shows the manifest's [Setting <key>] groups as a form and saves the choices in the
 * plugin's key file, whose path the desktop passes in STILLO_PLUGIN_SETTINGS. This header reads that file,
 * falls back to each group's Default= from the manifest (STILLO_PLUGIN_MANIFEST, else <id>.plugin in the
 * working directory), and tells the plugin when the user changes something. Header only; needs GLib and GIO:
 *
 *     cc -I/usr/share/stillo/plugin-sdk my-plugin.c $(pkg-config --cflags --libs gio-2.0)
 *
 *     StilloSettings *settings = stillo_settings_new(NULL);
 *     if (stillo_settings_get_boolean(settings, "show-cpu")) ...
 *     stillo_settings_on_change(settings, reload, NULL);   // runs on the GLib main loop
 *
 * Plugin API v1. The functions may grow; existing ones keep their behaviour. */
#ifndef STILLO_PLUGIN_H
#define STILLO_PLUGIN_H
#include <gio/gio.h>
#include <string.h>

typedef void (*StilloSettingsChanged)(gpointer data);

typedef struct {
    char *id, *path;
    GKeyFile *defaults; /* [Settings] key=Default from the manifest */
    GKeyFile *values;   /* the user's choices */
    GFileMonitor *monitor;
    StilloSettingsChanged changed;
    gpointer data;
} StilloSettings;

static inline void stillo_settings_reload_(StilloSettings *s) {
    g_key_file_unref(s->values);
    s->values = g_key_file_new();
    g_key_file_load_from_file(s->values, s->path, G_KEY_FILE_NONE, NULL);
}

static inline void stillo_settings_file_changed_(GFileMonitor *monitor, GFile *file, GFile *other,
                                                 GFileMonitorEvent event, gpointer data) {
    (void)monitor; (void)file; (void)other;
    StilloSettings *s = data;
    if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_CREATED &&
        event != G_FILE_MONITOR_EVENT_DELETED && event != G_FILE_MONITOR_EVENT_RENAMED &&
        event != G_FILE_MONITOR_EVENT_MOVED_IN)
        return;
    stillo_settings_reload_(s);
    if (s->changed) s->changed(s->data);
}

/* plugin_id NULL means STILLO_PLUGIN_ID from the environment. */
static inline StilloSettings *stillo_settings_new(const char *plugin_id) {
    StilloSettings *s = g_new0(StilloSettings, 1);
    const char *id = plugin_id ? plugin_id : g_getenv("STILLO_PLUGIN_ID");
    s->id = g_strdup(id ? id : "org.stillo.unnamed");
    const char *path = g_getenv("STILLO_PLUGIN_SETTINGS");
    g_autofree char *file = g_strconcat(s->id, ".ini", NULL);
    s->path = path && *path ? g_strdup(path)
                            : g_build_filename(g_get_user_config_dir(), "stillo", "plugins", file, NULL);
    s->defaults = g_key_file_new();
    /* The desktop passes the manifest's path; a plugin started by hand finds <id>.plugin beside it. */
    const char *given = g_getenv("STILLO_PLUGIN_MANIFEST");
    g_autofree char *manifest_name = given && *given ? g_strdup(given) : g_strconcat(s->id, ".plugin", NULL);
    g_autoptr(GKeyFile) manifest = g_key_file_new();
    if (g_key_file_load_from_file(manifest, manifest_name, G_KEY_FILE_NONE, NULL)) {
        g_auto(GStrv) groups = g_key_file_get_groups(manifest, NULL);
        for (guint n = 0; groups[n]; n++) {
            if (!g_str_has_prefix(groups[n], "Setting ")) continue;
            g_autofree char *fallback = g_key_file_get_string(manifest, groups[n], "Default", NULL);
            g_key_file_set_string(s->defaults, "Settings", groups[n] + strlen("Setting "), fallback ? fallback : "");
        }
    }
    s->values = g_key_file_new();
    stillo_settings_reload_(s);
    g_autoptr(GFile) watched = g_file_new_for_path(s->path);
    s->monitor = g_file_monitor_file(watched, G_FILE_MONITOR_NONE, NULL, NULL);
    if (s->monitor) g_signal_connect(s->monitor, "changed", G_CALLBACK(stillo_settings_file_changed_), s);
    return s;
}

/* The raw text of a setting: the user's choice, else the manifest's default, else NULL. Free it. */
static inline char *stillo_settings_get_string(StilloSettings *s, const char *key) {
    char *value = g_key_file_get_string(s->values, "Settings", key, NULL);
    return value ? value : g_key_file_get_string(s->defaults, "Settings", key, NULL);
}

static inline gboolean stillo_settings_get_boolean(StilloSettings *s, const char *key) {
    g_autofree char *value = stillo_settings_get_string(s, key);
    return value && (g_ascii_strcasecmp(value, "true") == 0 || g_str_equal(value, "1") ||
                     g_ascii_strcasecmp(value, "yes") == 0);
}

static inline double stillo_settings_get_number(StilloSettings *s, const char *key) {
    g_autofree char *value = stillo_settings_get_string(s, key);
    return value ? g_ascii_strtod(value, NULL) : 0;
}

/* Used when a setting has no default in a manifest, such as for a plugin built into the desktop. */
static inline void stillo_settings_set_default(StilloSettings *s, const char *key, const char *value) {
    g_key_file_set_string(s->defaults, "Settings", key, value);
}

/* Store a value, as Settings does. The change callback runs once the file monitor notices. */
static inline gboolean stillo_settings_set_string(StilloSettings *s, const char *key, const char *value) {
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_key_file_load_from_file(file, s->path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_key_file_set_string(file, "Settings", key, value);
    g_autofree char *dir = g_path_get_dirname(s->path);
    g_mkdir_with_parents(dir, 0700);
    gboolean saved = g_key_file_save_to_file(file, s->path, NULL);
    stillo_settings_reload_(s);
    return saved;
}

/* Whether the user has chosen a value (as opposed to the default applying). */
static inline gboolean stillo_settings_is_set(StilloSettings *s, const char *key) {
    return g_key_file_has_key(s->values, "Settings", key, NULL);
}

/* callback(data) after the user changed a setting. One callback per StilloSettings. */
static inline void stillo_settings_on_change(StilloSettings *s, StilloSettingsChanged callback, gpointer data) {
    s->changed = callback;
    s->data = data;
}

/* Open Settings > Plugins at this plugin's page. */
static inline void stillo_settings_open(StilloSettings *s) {
    const char *argv[] = {"stillo-settings", "--page", "plugins", "--plugin", s->id, NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
}

#endif
