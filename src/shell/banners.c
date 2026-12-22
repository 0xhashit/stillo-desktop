/* Notification banners: dunst draws them, the shell writes how long they stay, where they appear and how
 * they look. dunst uses only the first dunst/dunstrc it finds in XDG_CONFIG_DIRS, plus that file's drop-ins,
 * and stillo-core puts ~/.config/stillo/notifications first. So the shell copies Stillo's system dunstrc
 * there and adds a drop-in from Settings > Notifications, following light and dark mode, then asks dunst to
 * reload (dunst 1.10 and later; older ones read it at their next start).
 *
 * A banner leads with the sending app's icon and name. dunst finds only the icons an app sends, so a second
 * drop-in gives every installed app its desktop entry's icon as a default, and turns each app's choices from
 * Settings > Notifications (notification-apps) into rules: muted, center only, no previews. Sounds come from
 * one rule's script, which skips the apps listed in quiet-apps. */
#include "shell.h"
#include "notification-apps.h"

#include <glib/gstdio.h>
#include <string.h>

static GSettings *prefs;
static gboolean light, ready, per_app;
static const FgPalette *colors;
static guint pending;
static GAppInfoMonitor *app_monitor;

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

/* The banner's text: the app's name small and dimmed above the title and message, as on a phone. */
#define HEADER "<span size='small' alpha='62%'>%a</span>"

static const char *text_format(const char *style) {
    if (g_str_equal(style, "compact")) return "<b>%s</b>  %b";
    return HEADER "\\n<b>%s</b>\\n%b";
}

/* For an app whose previews are off: its name, without what the notification says. */
static const char *private_format(const char *style) {
    if (g_str_equal(style, "compact")) return "<b>%a</b>  Notification";
    return HEADER "\\n<b>Notification</b>";
}

static void write_style(GString *out, const char *style, const Palette *p) {
    gboolean compact = g_str_equal(style, "compact"), accent = g_str_equal(style, "accent"),
             minimal = g_str_equal(style, "minimal");
    int icon = compact ? 24 : 44;
    g_string_append_printf(out,
        "    corner_radius = %d\n"
        "    frame_width = %d\n"
        "    frame_color = \"%s\"\n"
        "    highlight = \"%s\"\n"
        "    separator_color = frame\n"
        "    font = Inter %s\n"
        "    padding = %d\n"
        "    horizontal_padding = %d\n"
        "    text_icon_padding = %d\n"
        "    width = (%s)\n"
        "    gap_size = %d\n"
        "    icon_position = %s\n"
        "    min_icon_size = %d\n"
        "    max_icon_size = %d\n"
        "    icon_corner_radius = %d\n"
        "    alignment = %s\n"
        "    vertical_alignment = center\n"
        "    line_height = %d\n"
        "    word_wrap = %s\n"
        "    ellipsize = end\n"
        "    progress_bar_height = 6\n"
        "    progress_bar_frame_width = 0\n"
        "    progress_bar_corner_radius = 3\n"
        "    format = \"%s\"\n",
        compact ? 12 : minimal ? 20 : 16,
        accent ? 2 : 1,
        accent ? p->accent : p->frame,
        p->accent,
        compact ? "9.5" : "10.5",
        compact ? 9 : 14,
        compact ? 12 : minimal ? 22 : 15,
        compact ? 10 : 13,
        compact ? "260, 360" : minimal ? "240, 380" : "340, 400",
        compact ? 6 : 10,
        minimal ? "off" : "left",
        icon, icon,
        compact ? 6 : 10,
        minimal ? "center" : "left",
        compact ? 0 : 2,
        compact ? "no" : "yes",
        text_format(style));
}

/* Writes a file only when its text changed, so that an unchanged setup does not reload dunst. GLib watches
 * the folders in XDG_CONFIG_DIRS for mimeapps.list, and ~/.config/stillo/notifications is one of them:
 * a write there would tell every app list (this one too) that the apps changed. So files go under dunst/. */
static gboolean write_changed(const char *path, const char *text, gboolean *changed) {
    char *old = NULL;
    gboolean same = g_file_get_contents(path, &old, NULL, NULL) && g_str_equal(old, text);
    g_free(old);
    if (same) return TRUE;
    GError *error = NULL;
    if (!g_file_set_contents(path, text, -1, &error)) {
        g_warning("Notification banners: %s", error->message);
        g_clear_error(&error);
        return FALSE;
    }
    *changed = TRUE;
    return TRUE;
}

/* ---- Apps: icons, and each app's choices from Settings ---- */

/* A dunst rule value: quotes, backslashes and glob characters become "?" (any one character). */
static char *pattern(const char *text) {
    char *copy = g_strdup(text);
    for (char *c = copy; *c; c++)
        if (strchr("\"\\*?[]", *c) || (unsigned char)*c < 0x20) *c = '?';
    return copy;
}

/* An icon file dunst can load: dunst expands default_icon like a shell word, so paths it would split or
 * expand are left out. */
static char *icon_file(GIcon *icon) {
    if (!icon) return NULL;
    char *path = NULL;
    if (G_IS_FILE_ICON(icon)) {
        path = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(icon)));
    } else {
        GtkIconInfo *info = gtk_icon_theme_lookup_by_gicon(gtk_icon_theme_get_default(), icon, 64,
                                                           GTK_ICON_LOOKUP_FORCE_SIZE);
        if (info) {
            const char *file = gtk_icon_info_get_filename(info);
            path = file ? g_strdup(file) : NULL;
            g_object_unref(info);
        }
    }
    if (path && (strpbrk(path, " \t\"'\\$`*?[]{}~;&|<>()") || !g_path_is_absolute(path))) g_clear_pointer(&path, g_free);
    return path;
}

static char *app_icon_file(GAppInfo *info) {
    return info ? icon_file(g_app_info_get_icon(info)) : NULL;
}

static char *entry_name(const char *id) {
    return g_str_has_suffix(id, ".desktop") ? g_strndup(id, strlen(id) - strlen(".desktop")) : g_strdup(id);
}

/* Rules for one app, once matched by its desktop-entry hint and once by the name it sends. */
static void app_rules(GString *out, guint n, const char *appname, const char *entry, const char *settings) {
    if (entry && *entry) {
        char *name = entry_name(entry), *match = pattern(name);
        g_string_append_printf(out, "\n[stillo-app-%u-entry]\n    desktop_entry = \"%s\"\n%s", n, match, settings);
        g_free(match);
        g_free(name);
    }
    if (appname && *appname) {
        char *match = pattern(appname);
        g_string_append_printf(out, "\n[stillo-app-%u-name]\n    appname = \"%s\"\n%s", n, match, settings);
        g_free(match);
    }
}

static void write_apps(const char *drop_dir, const char *dunst_dir, const char *style, gboolean *changed) {
    GString *out = g_string_new("# Written by stillo-shell: app icons and Settings > Notifications > Apps; edits here are replaced.\n");
    GString *quiet = g_string_new(NULL);
    gboolean sound = per_app && g_settings_get_boolean(prefs, "notification-sound");
    guint n = 0;
    /* A bell for senders with no icon and no app, such as scripts. */
    const char *bells[] = {"preferences-system-notifications", "notification-symbolic", "dialog-information", NULL};
    GIcon *bell = g_themed_icon_new_from_names((char **)bells, -1);
    char *bell_file = icon_file(bell);
    g_object_unref(bell);
    if (bell_file)
        g_string_append_printf(out, "\n[stillo-icon-default]\n    appname = \"*\"\n    default_icon = \"%s\"\n", bell_file);
    g_free(bell_file);
    /* Every installed app's icon, for senders that name their desktop entry but send no icon. */
    GList *all = g_app_info_get_all();
    for (GList *a = all; a; a = a->next) {
        const char *id = g_app_info_get_id(a->data);
        if (!id) continue;
        char *file = app_icon_file(a->data);
        if (!file) continue;
        char *name = entry_name(id), *match = pattern(name);
        g_string_append_printf(out, "\n[stillo-icon-%u]\n    desktop_entry = \"%s\"\n    default_icon = \"%s\"\n",
                               n++, match, file);
        g_free(match);
        g_free(name);
        g_free(file);
    }
    g_list_free_full(all, g_object_unref);
    if (sound)
        g_string_append_printf(out, "\n[stillo-sound]\n    appname = \"*\"\n    script = \"%s/stillo-notification-sound\"\n",
                               STILLO_LIBEXEC);
    /* Then the apps that have notified, with their choices. */
    GPtrArray *apps = per_app ? fg_note_apps_list(prefs) : g_ptr_array_new();
    for (guint i = 0; i < apps->len; i++) {
        FgNoteApp *app = g_ptr_array_index(apps, i);
        GString *settings = g_string_new(NULL);
        GDesktopAppInfo *info = fg_note_app_info(app->appname, app->entry);
        char *file = app_icon_file(info ? G_APP_INFO(info) : NULL);
        if (file) g_string_append_printf(settings, "    default_icon = \"%s\"\n", file);
        if (!app->allow) g_string_append(settings, "    skip_display = yes\n    history_ignore = yes\n");
        else if (!app->banners) g_string_append(settings, "    skip_display = yes\n");
        if (!app->previews) g_string_append_printf(settings, "    format = \"%s\"\n", private_format(style));
        if (!app->allow || !app->sound) {
            if (*app->appname) g_string_append_printf(quiet, "%s\n", app->appname);
            if (*app->entry) {
                char *name = entry_name(app->entry);
                g_string_append_printf(quiet, "%s\n", name);
                g_free(name);
            }
        }
        if (settings->len) app_rules(out, i, app->appname, app->entry, settings->str);
        g_string_free(settings, TRUE);
        g_free(file);
        if (info) g_object_unref(info);
    }
    g_ptr_array_unref(apps);
    char *path = g_build_filename(drop_dir, "60-stillo-apps.conf", NULL);
    write_changed(path, out->str, changed);
    g_free(path);
    path = g_build_filename(dunst_dir, "quiet-apps", NULL);
    gboolean unused = FALSE; /* the sound script reads this at each notification: no reload needed */
    write_changed(path, quiet->str, &unused);
    g_free(path);
    g_string_free(quiet, TRUE);
    g_string_free(out, TRUE);
}

static void write_config(void) {
    char *dir = g_build_filename(g_get_user_config_dir(), "stillo", "notifications", NULL);
    char *drop_dir = g_build_filename(dir, "dunst", "dunstrc.d", NULL);
    g_mkdir_with_parents(drop_dir, 0755);
    char *dunst_dir = g_build_filename(dir, "dunst", NULL);
    char *base = g_build_filename(dunst_dir, "dunstrc", NULL);
    char *system = system_dunstrc(dir);
    char *text = NULL;
    gboolean changed = FALSE;
    if (system && g_file_get_contents(system, &text, NULL, NULL)) {
        char *copy = g_strconcat("# Copied by stillo-shell from ", system, " at every sign-in; edits here are replaced.\n",
                                 text, NULL);
        write_changed(base, copy, &changed);
        g_free(copy);
    }
    g_free(text);

    char *style = g_settings_get_string(prefs, "notification-style");
    char *position = g_settings_get_string(prefs, "notification-position");
    int seconds = g_settings_get_int(prefs, "notification-timeout");
    gboolean sticky = g_settings_get_boolean(prefs, "notification-critical-sticky");
    /* The default look is tuned a little for banners; the other color themes use their own tones. */
    Palette own;
    g_autofree char *paper = NULL;
    const Palette *p = light ? &bright : &dark;
    if (colors && colors != &fg_palettes[0]) {
        const char *const *tones = light ? colors->light : colors->dark;
        paper = g_strconcat(tones[light ? FG_TONE_VIEW : FG_TONE_SURFACE], "f5", NULL);
        own = (Palette){paper, tones[FG_TONE_INK], tones[FG_TONE_BORDER], tones[FG_TONE_MUTED], tones[FG_TONE_ACCENT]};
        p = &own;
    }
    gboolean bottom = g_str_has_prefix(position, "bottom");
    /* Clear of the 36px top bar, or of the dock at the bottom. */
    int below = bottom ? 84 : 44;
    GString *out = g_string_new("# Written by stillo-shell from Settings > Notifications; edits here are replaced.\n");
    g_string_append_printf(out, "[global]\n    origin = %s\n    offset = %dx%d\n    sticky_history = no\n",
                           position, g_str_has_suffix(position, "center") ? 0 : 14, below);
    /* App icons the sender names are looked up in the desktop's icon theme, at banner size. */
    char *theme = NULL;
    g_object_get(gtk_settings_get_default(), "gtk-icon-theme-name", &theme, NULL);
    g_string_append_printf(out, "    enable_recursive_icon_lookup = true\n    icon_theme = \"%s%sAdwaita\"\n",
                           theme && *theme && !g_str_equal(theme, "Adwaita") ? theme : "",
                           theme && *theme && !g_str_equal(theme, "Adwaita") ? ", " : "");
    g_free(theme);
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
    write_changed(drop, out->str, &changed);
    write_apps(drop_dir, dunst_dir, style, &changed);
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
    if (running && changed) g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                               G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
    g_string_free(out, TRUE);
    g_free(drop);
    g_free(style);
    g_free(position);
    g_free(system);
    g_free(base);
    g_free(dunst_dir);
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

void fg_banners_set_look(gboolean is_light, const FgPalette *palette) {
    if (ready && light == is_light && colors == palette) return;
    light = is_light;
    colors = palette;
    write_soon();
}

static void apps_changed(GAppInfoMonitor *monitor, gpointer data) {
    (void)monitor; (void)data;
    write_soon();
}

static void icons_changed(GtkIconTheme *theme, gpointer data) {
    (void)theme; (void)data;
    write_soon();
}

void fg_banners_record(const char *appname, const char *entry) {
    static GHashTable *keys; /* "appname\nentry" -> the app's key, so each sender is looked up once */
    if (!per_app) return;
    if (!keys) keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    char *seen = g_strconcat(appname ? appname : "", "\n", entry ? entry : "", NULL);
    const char *key = g_hash_table_lookup(keys, seen);
    FgNoteApp *known = key ? fg_note_app_get(prefs, key) : NULL;
    if (known) { /* still listed: nothing to write */
        fg_note_app_free(known);
        g_free(seen);
        return;
    }
    /* A new app changes notification-apps, which rewrites the rules. */
    g_hash_table_insert(keys, seen, fg_note_app_record(prefs, appname, entry));
}

void fg_banners_init(gboolean is_light, const FgPalette *palette) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    gboolean usable = schema && g_settings_schema_has_key(schema, "notification-style");
    if (schema) g_settings_schema_unref(schema);
    if (!usable) return;
    prefs = g_settings_new("org.stillo.desktop");
    schema = g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE);
    per_app = schema && g_settings_schema_has_key(schema, "notification-apps") &&
              g_settings_schema_has_key(schema, "notification-sound");
    if (schema) g_settings_schema_unref(schema);
    g_signal_connect(prefs, "changed", G_CALLBACK(changed), NULL);
    app_monitor = g_app_info_monitor_get();
    g_signal_connect(app_monitor, "changed", G_CALLBACK(apps_changed), NULL);
    g_signal_connect(gtk_icon_theme_get_default(), "changed", G_CALLBACK(icons_changed), NULL);
    light = is_light;
    colors = palette;
    ready = TRUE;
    write_config();
}
