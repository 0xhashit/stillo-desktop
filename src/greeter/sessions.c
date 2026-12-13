/* Installed sessions: desktop files in wayland-sessions and xsessions of the system data folders. The wrapper
 * sets XDG_DATA_DIRS to the system folders only, so nothing outside them is offered. */
#include "greeter.h"
#include <string.h>

static void session_free(FgSession *s) {
    g_free(s->id);
    g_free(s->name);
    g_free(s->exec);
    g_free(s->desktop_names);
    g_free(s);
}

FgSession *fg_sessions_find(GPtrArray *sessions, const char *id) {
    for (guint i = 0; id && i < sessions->len; i++) {
        FgSession *s = g_ptr_array_index(sessions, i);
        if (g_str_equal(s->id, id)) return s;
    }
    return NULL;
}

static void load_dir(GPtrArray *sessions, const char *dir, gboolean x11) {
    g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
    if (!handle) return;
    const char *file;
    while ((file = g_dir_read_name(handle))) {
        if (!g_str_has_suffix(file, ".desktop")) continue;
        g_autofree char *id = g_strndup(file, strlen(file) - strlen(".desktop"));
        if (fg_sessions_find(sessions, id)) continue; /* the first data folder wins */
        g_autofree char *path = g_build_filename(dir, file, NULL);
        g_autoptr(GKeyFile) key = g_key_file_new();
        if (!g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, NULL)) continue;
        const char *group = G_KEY_FILE_DESKTOP_GROUP;
        if (g_key_file_get_boolean(key, group, "Hidden", NULL) || g_key_file_get_boolean(key, group, "NoDisplay", NULL))
            continue;
        g_autofree char *exec = g_key_file_get_string(key, group, "Exec", NULL);
        if (!exec || !*exec) continue;
        g_autofree char *try_exec = g_key_file_get_string(key, group, "TryExec", NULL);
        if (try_exec && *try_exec) {
            g_autofree char *found = g_find_program_in_path(try_exec);
            if (!found) continue;
        }
        FgSession *s = g_new0(FgSession, 1);
        s->id = g_steal_pointer(&id);
        s->name = g_key_file_get_locale_string(key, group, "Name", NULL, NULL);
        if (!s->name) s->name = g_strdup(s->id);
        s->exec = g_steal_pointer(&exec);
        g_auto(GStrv) names = g_key_file_get_string_list(key, group, "DesktopNames", NULL, NULL);
        if (names && names[0]) s->desktop_names = g_strjoinv(":", names);
        s->x11 = x11;
        g_ptr_array_add(sessions, s);
    }
}

static int order(gconstpointer a, gconstpointer b) {
    const FgSession *x = *(FgSession *const *)a, *y = *(FgSession *const *)b;
    gboolean sx = g_str_has_prefix(x->id, "stillo"), sy = g_str_has_prefix(y->id, "stillo");
    if (sx != sy) return sx ? -1 : 1;
    if (x->x11 != y->x11) return x->x11 ? 1 : -1;
    return g_utf8_collate(x->name, y->name);
}

GPtrArray *fg_sessions_load(void) {
    GPtrArray *sessions = g_ptr_array_new_with_free_func((GDestroyNotify)session_free);
    const char *const *dirs = g_get_system_data_dirs();
    for (int i = 0; dirs[i]; i++) {
        g_autofree char *dir = g_build_filename(dirs[i], "wayland-sessions", NULL);
        load_dir(sessions, dir, FALSE);
    }
    /* Xorg sessions start through xinit; without it they could not run. */
    g_autofree char *xinit = g_find_program_in_path("xinit");
    if (xinit) {
        for (int i = 0; dirs[i]; i++) {
            g_autofree char *dir = g_build_filename(dirs[i], "xsessions", NULL);
            load_dir(sessions, dir, TRUE);
        }
    }
    g_ptr_array_sort(sessions, order);
    return sessions;
}
