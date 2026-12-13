/* Links for app profiles: route an app's URL scheme to the profile that asked for it. See profile-links.h. */
#define _DEFAULT_SOURCE /* realpath */
#include "profile-links.h"
#include "profiles.h"
#include "tasks.h"
#include "../core/app-profile.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>

#define ROUTER_PREFIX "stillo-open-"
#define KEY_APP "X-Stillo-Profile-App"
#define KEY_PREVIOUS "X-Stillo-Previous-Handler"
#define DEFAULTS "Default Applications"

static char *applications_dir(void) {
    return g_build_filename(g_get_user_data_dir(), "applications", NULL);
}

static char *mimeapps_path(void) {
    return g_build_filename(g_get_user_config_dir(), "mimeapps.list", NULL);
}

static char *focus_path(void) {
    return g_build_filename(g_get_user_runtime_dir(), "stillo", "app-profile-focus.ini", NULL);
}

static gboolean valid_scheme(const char *s) {
    if (!s || !g_ascii_isalpha(*s)) return FALSE;
    for (const char *p = s; *p; p++)
        if (!g_ascii_isalnum(*p) && *p != '+' && *p != '-' && *p != '.') return FALSE;
    return TRUE;
}

/* An Exec argument, quoted as the desktop entry spec asks when it holds more than plain characters. */
static void exec_word(GString *out, const char *word) {
    gboolean plain = *word != '\0';
    for (const char *p = word; *p; p++)
        if (!g_ascii_isalnum(*p) && !strchr("/._-+:@,", *p)) plain = FALSE;
    if (out->len) g_string_append_c(out, ' ');
    if (plain) {
        g_string_append(out, word);
        return;
    }
    g_string_append_c(out, '"');
    for (const char *p = word; *p; p++) {
        if (strchr("\"`$\\", *p)) g_string_append_c(out, '\\');
        if (*p == '%') g_string_append_c(out, '%');
        g_string_append_c(out, *p);
    }
    g_string_append_c(out, '"');
}

/* This program, so the handler runs the same shell (the installed one, or a build under test). */
static char *self_path(void) {
    char path[PATH_MAX];
    if (realpath("/proc/self/exe", path)) return g_strdup(path);
    return g_strdup("stillo-shell");
}

/* The first desktop id of a mimeapps.list value ("a.desktop;b.desktop;"), or NULL. */
static char *first_entry(const char *value) {
    if (!value) return NULL;
    const char *end = strchr(value, ';');
    char *first = end ? g_strndup(value, end - value) : g_strdup(value);
    g_strstrip(first);
    if (*first) return first;
    g_free(first);
    return NULL;
}

/* Every x-scheme-handler the app's desktop file lists. */
static GPtrArray *schemes_of(GDesktopAppInfo *app) {
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    const char *const *types = g_app_info_get_supported_types(G_APP_INFO(app));
    for (const char *const *t = types; t && *t; t++) {
        if (!g_str_has_prefix(*t, "x-scheme-handler/")) continue;
        g_autofree char *scheme = g_ascii_strdown(*t + strlen("x-scheme-handler/"), -1);
        /* The shell never routes the web or files: those belong to the browser and the file manager. */
        if (!valid_scheme(scheme) || g_str_equal(scheme, "http") || g_str_equal(scheme, "https") ||
            g_str_equal(scheme, "file") || g_str_equal(scheme, "mailto")) continue;
        gboolean seen = FALSE;
        for (guint i = 0; !seen && i < out->len; i++) seen = g_str_equal(g_ptr_array_index(out, i), scheme);
        if (!seen) g_ptr_array_add(out, g_steal_pointer(&scheme));
    }
    return out;
}

/* Whether the app has a profile that does not use its existing data, so links need routing. */
static gboolean needs_routing(GDesktopAppInfo *app) {
    g_auto(GStrv) profiles = fg_profiles_for(app);
    if (!profiles) return FALSE;
    g_autofree char *main = fg_profiles_main(app);
    for (char **p = profiles; *p; p++)
        if (g_strcmp0(*p, main) != 0) return TRUE;
    return FALSE;
}

static gboolean write_if_changed(const char *path, const char *content) {
    g_autofree char *old = NULL;
    if (g_file_get_contents(path, &old, NULL, NULL) && g_str_equal(old, content)) return FALSE;
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    if (!g_file_set_contents(path, content, -1, &error)) g_warning("App profile links: %s", error->message);
    return TRUE;
}

/* Make the shell the handler of each routed scheme, and hand back the schemes that no longer need it. */
static void sync_handlers(void) {
    g_autofree char *apps_dir = applications_dir();
    g_autofree char *list_path = mimeapps_path();
    g_autoptr(GKeyFile) list = g_key_file_new();
    g_key_file_load_from_file(list, list_path, G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS, NULL);
    gboolean list_changed = FALSE;

    g_autoptr(GHashTable) wanted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    g_auto(GStrv) ids = fg_profiles_apps();
    for (char **id = ids; *id; id++) {
        GDesktopAppInfo *app = g_desktop_app_info_new(*id);
        if (!app) continue;
        if (needs_routing(app)) {
            g_autoptr(GPtrArray) schemes = schemes_of(app);
            for (guint i = 0; i < schemes->len; i++) {
                const char *scheme = g_ptr_array_index(schemes, i);
                if (!g_hash_table_contains(wanted, scheme))
                    g_hash_table_insert(wanted, g_strdup(scheme), g_object_ref(app));
            }
        }
        g_object_unref(app);
    }

    /* Hand back schemes the shell routes but no longer needs to. */
    g_autoptr(GDir) dir = g_dir_open(apps_dir, 0, NULL);
    for (const char *name; dir && (name = g_dir_read_name(dir));) {
        if (!g_str_has_prefix(name, ROUTER_PREFIX) || !g_str_has_suffix(name, ".desktop")) continue;
        g_autofree char *scheme = g_strndup(name + strlen(ROUTER_PREFIX),
                                            strlen(name) - strlen(ROUTER_PREFIX) - strlen(".desktop"));
        if (g_hash_table_contains(wanted, scheme)) continue;
        g_autofree char *path = g_build_filename(apps_dir, name, NULL);
        g_autoptr(GKeyFile) entry = g_key_file_new();
        if (!g_key_file_load_from_file(entry, path, G_KEY_FILE_NONE, NULL) ||
            !g_key_file_has_key(entry, G_KEY_FILE_DESKTOP_GROUP, KEY_APP, NULL)) continue;
        g_autofree char *key = g_strconcat("x-scheme-handler/", scheme, NULL);
        g_autofree char *current = first_entry(g_key_file_get_string(list, DEFAULTS, key, NULL));
        if (g_strcmp0(current, name) == 0) {
            g_autofree char *previous = g_key_file_get_string(entry, G_KEY_FILE_DESKTOP_GROUP, KEY_PREVIOUS, NULL);
            if (previous && *previous) g_key_file_set_string(list, DEFAULTS, key, previous);
            else g_key_file_remove_key(list, DEFAULTS, key, NULL);
            list_changed = TRUE;
        }
        g_unlink(path);
    }

    g_autofree char *self = self_path();
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init(&iter, wanted);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        const char *scheme = k;
        GDesktopAppInfo *app = v;
        g_autofree char *name = g_strconcat(ROUTER_PREFIX, scheme, ".desktop", NULL);
        g_autofree char *path = g_build_filename(apps_dir, name, NULL);
        g_autofree char *key = g_strconcat("x-scheme-handler/", scheme, NULL);
        g_autofree char *current = g_key_file_get_string(list, DEFAULTS, key, NULL);
        g_autofree char *current_first = first_entry(current);

        g_autoptr(GKeyFile) old = g_key_file_new();
        g_autofree char *previous = NULL;
        if (g_key_file_load_from_file(old, path, G_KEY_FILE_NONE, NULL))
            previous = g_key_file_get_string(old, G_KEY_FILE_DESKTOP_GROUP, KEY_PREVIOUS, NULL);
        /* Whatever holds the scheme now (the app re-registering itself, say) is what goes back later. */
        if (g_strcmp0(current_first, name) != 0) {
            g_free(previous);
            previous = g_strdup(current ? current : "");
        }

        GString *exec = g_string_new(NULL);
        exec_word(exec, self);
        exec_word(exec, "--open-uri");
        exec_word(exec, g_app_info_get_id(G_APP_INFO(app)));
        g_string_append(exec, " %u");
        g_autoptr(GKeyFile) entry = g_key_file_new();
        const char *group = G_KEY_FILE_DESKTOP_GROUP;
        g_key_file_set_string(entry, group, "Type", "Application");
        g_key_file_set_string(entry, group, "Name", g_app_info_get_name(G_APP_INFO(app)));
        g_autofree char *comment = g_strdup_printf("Opens %s links in the profile of %s that asked for them",
                                                   scheme, g_app_info_get_name(G_APP_INFO(app)));
        g_key_file_set_string(entry, group, "Comment", comment);
        g_autofree char *icon = g_desktop_app_info_get_string(app, "Icon");
        if (icon) g_key_file_set_string(entry, group, "Icon", icon);
        g_key_file_set_string(entry, group, "Exec", exec->str);
        g_string_free(exec, TRUE);
        g_key_file_set_boolean(entry, group, "NoDisplay", TRUE);
        g_autofree char *mime = g_strconcat(key, ";", NULL);
        g_key_file_set_string(entry, group, "MimeType", mime);
        g_key_file_set_string(entry, group, KEY_APP, g_app_info_get_id(G_APP_INFO(app)));
        g_key_file_set_string(entry, group, KEY_PREVIOUS, previous ? previous : "");
        g_autofree char *content = g_key_file_to_data(entry, NULL, NULL);
        write_if_changed(path, content);

        if (g_strcmp0(current_first, name) != 0) {
            g_autofree char *value = g_strconcat(name, ";", NULL);
            g_key_file_set_string(list, DEFAULTS, key, value);
            list_changed = TRUE;
        }
    }

    if (list_changed) {
        g_autoptr(GError) error = NULL;
        g_autofree char *config_dir = g_path_get_dirname(list_path);
        g_mkdir_with_parents(config_dir, 0700);
        if (!g_key_file_save_to_file(list, list_path, &error)) g_warning("App profile links: %s", error->message);
    }
}

/* ---------------------------------------------------- Last active profile */

static GKeyFile *focus;

static void record_focus(gpointer data) {
    (void)data;
    GPtrArray *tasks = fg_tasks_list();
    for (guint i = 0; tasks && i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        if (!task->active) continue;
        GDesktopAppInfo *app = fg_task_app(task);
        if (!app) continue;
        g_autofree char *profile = fg_profiles_of_task(app, task);
        if (!profile) continue;
        const char *id = g_app_info_get_id(G_APP_INFO(app));
        g_autofree char *old = g_key_file_get_string(focus, "Focus", id, NULL);
        if (g_strcmp0(old, profile) == 0) continue;
        g_key_file_set_string(focus, "Focus", id, profile);
        g_autofree char *path = focus_path();
        g_autofree char *content = g_key_file_to_data(focus, NULL, NULL);
        write_if_changed(path, content);
    }
}

static GFileMonitor *list_monitor, *apps_monitor;
static guint pending;

static gboolean sync_now(gpointer data) {
    (void)data;
    pending = 0;
    sync_handlers();
    return G_SOURCE_REMOVE;
}

static void sync_later(void) {
    if (!pending) pending = g_timeout_add(300, sync_now, NULL);
}

static void file_changed(GFileMonitor *m, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)m; (void)file; (void)other; (void)data;
    if (event == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || event == G_FILE_MONITOR_EVENT_CREATED ||
        event == G_FILE_MONITOR_EVENT_DELETED || event == G_FILE_MONITOR_EVENT_MOVED_IN ||
        event == G_FILE_MONITOR_EVENT_RENAMED) sync_later();
}

static void installed_changed(GAppInfoMonitor *m, gpointer data) {
    (void)m; (void)data;
    sync_later();
}

void fg_profile_links_init(void) {
    focus = g_key_file_new();
    g_autofree char *path = focus_path();
    g_key_file_load_from_file(focus, path, G_KEY_FILE_NONE, NULL);
    fg_profiles_watch(sync_later);
    fg_tasks_watch(record_focus, NULL);
    g_autofree char *list_path = mimeapps_path();
    g_autoptr(GFile) list = g_file_new_for_path(list_path);
    list_monitor = g_file_monitor_file(list, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (list_monitor) g_signal_connect(list_monitor, "changed", G_CALLBACK(file_changed), NULL);
    (void)apps_monitor;
    g_signal_connect(g_app_info_monitor_get(), "changed", G_CALLBACK(installed_changed), NULL);
    sync_handlers();
}

/* ------------------------------------------------------------- Delivery */

/* Profiles of the app that have a process running, from the STILLO_APP_PROFILE tag of this user's processes. */
static GPtrArray *running_profiles(const char *id) {
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    g_autofree char *prefix = g_strconcat(id, ":", NULL);
    g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
    pid_t self = getpid();
    for (const char *name; proc && (name = g_dir_read_name(proc));) {
        if (!isdigit((unsigned char)name[0])) continue;
        pid_t pid = (pid_t)atoi(name);
        char tag[512];
        if (pid == self || !fg_app_profile_of_pid(pid, tag, sizeof tag) || !g_str_has_prefix(tag, prefix)) continue;
        const char *profile = tag + strlen(prefix);
        gboolean seen = FALSE;
        for (guint i = 0; !seen && i < out->len; i++) seen = g_str_equal(g_ptr_array_index(out, i), profile);
        if (!seen) g_ptr_array_add(out, g_strdup(profile));
    }
    return out;
}

static gboolean contains(GPtrArray *list, const char *value) {
    for (guint i = 0; value && i < list->len; i++)
        if (g_str_equal(g_ptr_array_index(list, i), value)) return TRUE;
    return FALSE;
}

int fg_profile_links_open_command(const char *desktop_id, const char *uri) {
    if (!desktop_id || !*desktop_id || !uri || !*uri) {
        g_printerr("Usage: stillo-shell --open-uri DESKTOP-ID URI\n");
        return 2;
    }
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new(desktop_id);
    if (!app) {
        g_printerr("No installed app has the desktop id %s\n", desktop_id);
        return 1;
    }
    g_auto(GStrv) profiles = fg_profiles_for(app);
    if (!profiles) {
        /* The app lost its profiles: open the link as the system would have. */
        GList uris = {.data = (gpointer)uri};
        g_autoptr(GError) error = NULL;
        if (g_app_info_launch_uris(G_APP_INFO(app), &uris, NULL, &error)) return 0;
        g_printerr("Could not open %s: %s\n", uri, error->message);
        return 1;
    }
    g_autofree char *main = fg_profiles_main(app);
    g_autoptr(GKeyFile) file = g_key_file_new();
    g_autofree char *path = focus_path();
    g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL);
    g_autofree char *last = g_key_file_get_string(file, "Focus", desktop_id, NULL);
    if (last && !g_strv_contains((const char *const *)profiles, last)) g_clear_pointer(&last, g_free);
    g_autoptr(GPtrArray) running = running_profiles(desktop_id);

    /* The main profile often runs without a tag (started before it had profiles), so it counts as running. */
    const char *target;
    if (last && (!running->len || contains(running, last) || g_strcmp0(last, main) == 0)) target = last;
    else if (running->len == 1 && !main) target = g_ptr_array_index(running, 0);
    else if (running->len && !last) target = main ? main : g_ptr_array_index(running, 0);
    else if (running->len) target = g_ptr_array_index(running, 0);
    else target = main ? main : profiles[0];
    if (g_getenv("STILLO_PROFILE_LINKS_DEBUG"))
        g_printerr("stillo-shell: %s goes to %s profile %s\n", uri, desktop_id, target);
    return fg_profiles_launch_uri(app, target, uri) ? 0 : 1;
}
