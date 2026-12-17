/* App profiles: configuration, isolated launches and the profile editor. See profiles.h. */
#define _DEFAULT_SOURCE /* realpath */
#include "profiles.h"
#include "../core/app-profile.h"

#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include <gdk/gdkwayland.h>

enum { ISOLATE_AUTO, ISOLATE_USER_DATA_DIR, ISOLATE_XDG, ISOLATE_HOME };
static const char *const isolation_names[] = {"auto", "user-data-dir", "xdg", "home", NULL};

static GKeyFile *config;
static GFileMonitor *monitor;
static GPtrArray *watchers;

static char *config_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "app-profiles.ini", NULL);
}

static void config_changed(GFileMonitor *m, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)m; (void)file; (void)other; (void)data;
    if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_DELETED &&
        event != G_FILE_MONITOR_EVENT_CREATED && event != G_FILE_MONITOR_EVENT_MOVED_IN &&
        event != G_FILE_MONITOR_EVENT_RENAMED) return;
    g_clear_pointer(&config, g_key_file_unref);
    for (guint i = 0; watchers && i < watchers->len; i++) ((FgProfilesChanged)g_ptr_array_index(watchers, i))();
}

static GKeyFile *load(void) {
    if (config) return config;
    config = g_key_file_new();
    g_autofree char *path = config_path();
    g_key_file_load_from_file(config, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    if (!monitor) {
        g_autoptr(GFile) file = g_file_new_for_path(path);
        monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
        if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(config_changed), NULL);
    }
    return config;
}

void fg_profiles_watch(FgProfilesChanged changed) {
    if (!watchers) watchers = g_ptr_array_new();
    g_ptr_array_add(watchers, changed);
    load();
}

static const char *app_id(GDesktopAppInfo *app) {
    return g_app_info_get_id(G_APP_INFO(app));
}

GStrv fg_profiles_for(GDesktopAppInfo *app) {
    if (!app || !app_id(app)) return NULL;
    gsize count = 0;
    g_auto(GStrv) names = g_key_file_get_string_list(load(), app_id(app), "Profiles", &count, NULL);
    if (!names || !count) return NULL;
    GPtrArray *clean = g_ptr_array_new();
    for (gsize i = 0; i < count; i++) {
        g_strstrip(names[i]);
        gboolean seen = !*names[i];
        for (guint j = 0; !seen && j < clean->len; j++) seen = g_str_equal(g_ptr_array_index(clean, j), names[i]);
        if (!seen) g_ptr_array_add(clean, g_strdup(names[i]));
    }
    if (!clean->len) {
        g_ptr_array_free(clean, TRUE);
        return NULL;
    }
    g_ptr_array_add(clean, NULL);
    return (GStrv)g_ptr_array_free(clean, FALSE);
}

/* The profile that uses the app's existing data, or NULL. */
static char *main_profile(GDesktopAppInfo *app, GStrv profiles) {
    if (!profiles) return NULL;
    g_autofree char *value = g_key_file_get_string(load(), app_id(app), "Main", NULL);
    if (!value) return g_strdup(profiles[0]);
    g_strstrip(value);
    return g_strv_contains((const char *const *)profiles, value) ? g_steal_pointer(&value) : NULL;
}

static int isolation_of(GDesktopAppInfo *app) {
    g_autofree char *value = g_key_file_get_string(load(), app_id(app), "Isolation", NULL);
    for (int i = 0; value && isolation_names[i]; i++)
        if (g_ascii_strcasecmp(g_strstrip(value), isolation_names[i]) == 0) return i;
    return ISOLATE_AUTO;
}

char *fg_profiles_of_task(GDesktopAppInfo *app, FgTask *task) {
    g_auto(GStrv) profiles = fg_profiles_for(app);
    if (!profiles) return NULL;
    if (task->profile && g_strcmp0(task->profile_app, app_id(app)) == 0) return g_strdup(task->profile);
    return main_profile(app, profiles);
}

/* ------------------------------------------------------------ Launching */

static char *slug(const char *text) {
    GString *out = g_string_new(NULL);
    for (const char *p = text; *p; p++)
        g_string_append_c(out, g_ascii_isalnum(*p) || *p == '-' || *p == '_' || (*p == '.' && out->len) ? *p : '_');
    return g_string_free(out, FALSE);
}

static char *profile_dir(GDesktopAppInfo *app, const char *profile) {
    g_autofree char *base = g_strdup(app_id(app));
    if (g_str_has_suffix(base, ".desktop")) base[strlen(base) - 8] = '\0';
    g_autofree char *a = slug(base), *p = slug(profile);
    return g_build_filename(g_get_user_data_dir(), "stillo", "app-profiles", a, p, NULL);
}

/* Whether a program is Chromium or Electron based, following wrapper scripts a few levels deep. */
static gboolean chromium_like(const char *program, int depth) {
    if (!program || depth > 3) return FALSE;
    g_autofree char *found = g_path_is_absolute(program) ? g_strdup(program) : g_find_program_in_path(program);
    if (!found) return FALSE;
    g_autofree char *real = realpath(found, NULL);
    const char *path = real ? real : found;
    g_autofree char *name = g_ascii_strdown(g_path_get_basename(path), -1);
    const char *names[] = {"chrom", "electron", "brave", "vivaldi", "msedge", "microsoft-edge", "opera", NULL};
    for (int i = 0; names[i]; i++) if (strstr(name, names[i])) return TRUE;
    g_autofree char *dir = g_path_get_dirname(path);
    const char *markers[] = {"resources.pak", "chrome_100_percent.pak", "resources/app.asar", NULL};
    for (int i = 0; markers[i]; i++) {
        g_autofree char *marker = g_build_filename(dir, markers[i], NULL);
        if (g_file_test(marker, G_FILE_TEST_EXISTS)) return TRUE;
    }
    /* A wrapper script: look at the programs it names. */
    g_autofree char *text = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &text, &length, NULL) || length < 2 || strncmp(text, "#!", 2) != 0) return FALSE;
    if (length > 65536) text[65536] = '\0';
    g_autofree char *lower = g_ascii_strdown(text, -1);
    if (strstr(lower, "electron") || strstr(lower, "app.asar")) return TRUE;
    for (char *p = text; (p = strchr(p, '/'));) {
        if (p > text && !strchr(" \t\n\"'=(", p[-1])) { p++; continue; }
        size_t n = strcspn(p, " \t\n\"';|&)$");
        g_autofree char *candidate = g_strndup(p, n);
        p += n ? n : 1;
        if (g_strcmp0(candidate, path) != 0 && g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE) &&
            !g_file_test(candidate, G_FILE_TEST_IS_DIR) && !g_str_has_prefix(candidate, "/bin/") &&
            !g_str_has_prefix(candidate, "/usr/bin/env") && chromium_like(candidate, depth + 1)) return TRUE;
    }
    return FALSE;
}

/* The Exec line as argv, with field codes expanded. uri, when not NULL, goes where %u or %U stands (a local
 * file:// URI also where %f or %F stands), or at the end when the line has no such code. */
static GStrv exec_argv(GDesktopAppInfo *app, const char *action, const char *uri, GError **error) {
    g_autofree char *exec = NULL;
    if (action) {
        g_autoptr(GKeyFile) file = g_key_file_new();
        g_autofree char *group = g_strconcat("Desktop Action ", action, NULL);
        if (g_key_file_load_from_file(file, g_desktop_app_info_get_filename(app), G_KEY_FILE_NONE, error))
            exec = g_key_file_get_string(file, group, "Exec", error);
    } else {
        exec = g_desktop_app_info_get_string(app, "Exec");
    }
    if (!exec) {
        if (error && !*error) g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The app has no command to run");
        return NULL;
    }
    g_auto(GStrv) words = NULL;
    if (!g_shell_parse_argv(exec, NULL, &words, error)) return NULL;
    GPtrArray *argv = g_ptr_array_new();
    gboolean placed = FALSE;
    for (char **w = words; *w; w++) {
        if (strlen(*w) == 2 && (*w)[0] == '%' && strchr("fFuUdDnNvmi", (*w)[1])) {
            if (uri && !placed && strchr("uU", (*w)[1])) {
                g_ptr_array_add(argv, g_strdup(uri));
                placed = TRUE;
            } else if (uri && !placed && strchr("fF", (*w)[1])) {
                char *path = g_filename_from_uri(uri, NULL, NULL);
                if (path) {
                    g_ptr_array_add(argv, path);
                    placed = TRUE;
                }
            }
            continue;
        }
        GString *word = g_string_new(NULL);
        for (const char *p = *w; *p; p++) {
            if (*p != '%' || !p[1]) { g_string_append_c(word, *p); continue; }
            p++;
            if (*p == '%') g_string_append_c(word, '%');
            else if (*p == 'c') g_string_append(word, g_app_info_get_name(G_APP_INFO(app)));
            else if (*p == 'k') g_string_append(word, g_desktop_app_info_get_filename(app));
        }
        g_ptr_array_add(argv, g_string_free(word, FALSE));
    }
    if (uri && !placed) g_ptr_array_add(argv, g_strdup(uri));
    g_ptr_array_add(argv, NULL);
    return (GStrv)g_ptr_array_free(argv, FALSE);
}

/* The program an Exec line runs, past an "env VAR=value" prefix. */
static const char *program_of(GStrv argv) {
    guint i = 0;
    if (argv[i] && (g_str_equal(argv[i], "env") || g_str_has_suffix(argv[i], "/env"))) {
        for (i++; argv[i] && (argv[i][0] == '-' || strchr(argv[i], '=')); i++) {}
    }
    return argv[i];
}

static gboolean has_switch(GStrv argv, const char *name) {
    for (char **a = argv; *a; a++) if (g_str_has_prefix(*a, name)) return TRUE;
    return FALSE;
}

static gboolean command_line; /* stillo-shell --open-profile: report on stderr, not in a dialog */

static void report(GDesktopAppInfo *app, GtkWidget *from, const char *message) {
    if (command_line) {
        g_printerr("Could not open %s: %s\n", g_app_info_get_display_name(G_APP_INFO(app)), message);
        return;
    }
    GtkWidget *parent = from ? gtk_widget_get_toplevel(from) : NULL;
    GtkWidget *dialog = gtk_message_dialog_new(GTK_IS_WINDOW(parent) ? GTK_WINDOW(parent) : NULL,
        GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
        "Could not open %s", g_app_info_get_display_name(G_APP_INFO(app)));
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

static gboolean launch(GDesktopAppInfo *app, const char *action, const char *profile, const char *uri, GtkWidget *from) {
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = exec_argv(app, action, uri, &error);
    if (!argv || !program_of(argv)) {
        report(app, from, error ? error->message : "The app has no command to run");
        return FALSE;
    }
    g_auto(GStrv) profiles = fg_profiles_for(app);
    g_autofree char *main = main_profile(app, profiles);
    GdkDisplay *display = from ? gtk_widget_get_display(from) : gdk_display_get_default();
    /* Without a display (a restore before the session is up) there is no startup notification. */
    g_autoptr(GAppLaunchContext) context = display ? G_APP_LAUNCH_CONTEXT(gdk_display_get_app_launch_context(display))
                                                   : g_app_launch_context_new();
    if (display) gdk_app_launch_context_set_timestamp(GDK_APP_LAUNCH_CONTEXT(context), gtk_get_current_event_time());
    char **env = g_app_launch_context_get_environment(context);
    if (!env || !*env) {
        g_strfreev(env);
        env = g_get_environ();
    }
    g_autofree char *startup = display ? g_app_launch_context_get_startup_notify_id(context, G_APP_INFO(app), NULL) : NULL;
    if (startup) {
        env = g_environ_setenv(env, "DESKTOP_STARTUP_ID", startup, TRUE);
        if (GDK_IS_WAYLAND_DISPLAY(display)) env = g_environ_setenv(env, "XDG_ACTIVATION_TOKEN", startup, TRUE);
    }
    g_autofree char *tag = g_strconcat(app_id(app), ":", profile, NULL);
    env = g_environ_setenv(env, FG_APP_PROFILE_ENV, tag, TRUE);
    GPtrArray *args = g_ptr_array_new_with_free_func(g_free);
    for (char **a = argv; *a; a++) g_ptr_array_add(args, g_strdup(*a));
    /* Two GPUs: Chromium-based apps through Xwayland, also those with their own Electron that read no flags file
     * (Discord, Slack); see src/core/gpu-quirk.c. */
    if (g_strcmp0(g_getenv("STILLO_CHROMIUM_X11"), "1") == 0 && !has_switch(argv, "--ozone-platform") &&
        chromium_like(program_of(argv), 0))
        g_ptr_array_add(args, g_strdup("--ozone-platform=x11"));
    if (g_strcmp0(profile, main) != 0) {
        g_autofree char *dir = profile_dir(app, profile);
        g_mkdir_with_parents(dir, 0700);
        int isolation = isolation_of(app);
        if (isolation == ISOLATE_AUTO)
            isolation = chromium_like(program_of(argv), 0) ? ISOLATE_USER_DATA_DIR : ISOLATE_XDG;
        if (isolation == ISOLATE_USER_DATA_DIR) {
            g_autofree char *data = g_build_filename(dir, "user-data", NULL);
            if (!has_switch(argv, "--user-data-dir")) g_ptr_array_add(args, g_strconcat("--user-data-dir=", data, NULL));
        } else {
            g_autofree char *root = isolation == ISOLATE_HOME ? g_build_filename(dir, "home", NULL) : g_strdup(dir);
            const char *vars[][2] = {{"XDG_CONFIG_HOME", ".config"}, {"XDG_DATA_HOME", ".local/share"},
                                     {"XDG_CACHE_HOME", ".cache"}, {"XDG_STATE_HOME", ".local/state"}};
            for (guint i = 0; i < G_N_ELEMENTS(vars); i++) {
                g_autofree char *path = g_build_filename(root, vars[i][1], NULL);
                g_mkdir_with_parents(path, 0700);
                env = g_environ_setenv(env, vars[i][0], path, TRUE);
            }
            if (isolation == ISOLATE_HOME) env = g_environ_setenv(env, "HOME", root, TRUE);
        }
    }
    g_ptr_array_add(args, NULL);
    g_autofree char *cwd = g_desktop_app_info_get_string(app, "Path");
    GPid pid = 0;
    gboolean ok = g_spawn_async(cwd && *cwd ? cwd : NULL, (char **)args->pdata, env, G_SPAWN_SEARCH_PATH,
                                NULL, NULL, &pid, &error);
    g_ptr_array_unref(args);
    g_strfreev(env);
    if (ok) {
        fg_app_profile_record(pid, tag);
        g_spawn_close_pid(pid);
    }
    if (!ok) {
        if (startup) g_app_launch_context_launch_failed(context, startup);
        report(app, from, error->message);
    }
    return ok;
}

gboolean fg_profiles_launch(GDesktopAppInfo *app, const char *action, const char *profile, GtkWidget *from) {
    return launch(app, action, profile, NULL, from);
}

gboolean fg_profiles_launch_uri(GDesktopAppInfo *app, const char *profile, const char *uri) {
    command_line = TRUE;
    return launch(app, NULL, profile, uri, NULL);
}

char *fg_profiles_main(GDesktopAppInfo *app) {
    g_auto(GStrv) profiles = fg_profiles_for(app);
    return main_profile(app, profiles);
}

GStrv fg_profiles_apps(void) {
    GPtrArray *ids = g_ptr_array_new();
    g_auto(GStrv) groups = g_key_file_get_groups(load(), NULL);
    for (char **g = groups; g && *g; g++) {
        gsize count = 0;
        g_auto(GStrv) names = g_key_file_get_string_list(load(), *g, "Profiles", &count, NULL);
        if (count) g_ptr_array_add(ids, g_strdup(*g));
    }
    g_ptr_array_add(ids, NULL);
    return (GStrv)g_ptr_array_free(ids, FALSE);
}

int fg_profiles_open_command(const char *desktop_id, const char *profile) {
    command_line = TRUE;
    if (!desktop_id || !*desktop_id || !profile || !*profile) {
        g_printerr("Usage: stillo-shell --open-profile DESKTOP-ID PROFILE\n");
        return 2;
    }
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new(desktop_id);
    if (!app) {
        g_printerr("No installed app has the desktop id %s\n", desktop_id);
        return 1;
    }
    return fg_profiles_launch(app, NULL, profile, NULL) ? 0 : 1;
}

/* -------------------------------------------------------- Settings page */

/* Profiles are edited on the Apps page of Stillo Settings, which opens on this app. */
void fg_profiles_edit(GDesktopAppInfo *app, GtkWidget *from) {
    g_autofree char *quoted = g_shell_quote(app_id(app));
    g_autofree char *command = g_strdup_printf("stillo-settings --page apps --app %s", quoted);
    g_autoptr(GError) error = NULL;
    /* Launched with a launch context, so an open Settings window comes to the front. */
    g_autoptr(GAppInfo) settings = g_app_info_create_from_commandline(command, NULL,
        G_APP_INFO_CREATE_SUPPORTS_STARTUP_NOTIFICATION, &error);
    if (!settings) {
        report(app, from, error->message);
        return;
    }
    g_autoptr(GdkAppLaunchContext) context = gdk_display_get_app_launch_context(
        from ? gtk_widget_get_display(from) : gdk_display_get_default());
    gdk_app_launch_context_set_timestamp(context, gtk_get_current_event_time());
    if (!g_app_info_launch(settings, NULL, G_APP_LAUNCH_CONTEXT(context), &error)) report(app, from, error->message);
}
