// Saved sessions: snapshot the windows of the running session and bring them back at the next login.
#include "session.h"
#include <errno.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <string.h>
#include <unistd.h>

#define CLAIM_WINDOW_US (120 * G_USEC_PER_SEC)

static const char *placement_nicks[] = {"floating", "zone", "maximized", "fullscreen"};

FgPlacement fg_placement_from_nick(const char *nick) {
    for (int i = 0; i < (int)G_N_ELEMENTS(placement_nicks); ++i) {
        if (g_strcmp0(nick, placement_nicks[i]) == 0)
            return (FgPlacement)i;
    }
    return FG_PLACE_FLOATING;
}

static char *state_path(const char *name) {
    return g_build_filename(g_get_user_state_dir(), "stillo", name, NULL);
}

static char *frozen_path(void) {
    return g_build_filename(g_get_user_runtime_dir(), "stillo-session-frozen", NULL);
}

FgSession *fg_session_new(void) {
    return g_new0(FgSession, 1);
}

static FgSavedWindow *append(FgSession *s) {
    if (s->count == s->capacity) {
        s->capacity = MAX(8, s->capacity * 2);
        s->windows = g_renew(FgSavedWindow, s->windows, s->capacity);
    }
    FgSavedWindow *w = &s->windows[s->count++];
    memset(w, 0, sizeof *w);
    return w;
}

static char *read_proc(pid_t pid, const char *name, gsize *length) {
    g_autofree char *path = g_strdup_printf("/proc/%d/%s", (int)pid, name);
    char *data = NULL;
    if (!g_file_get_contents(path, &data, length, NULL))
        return NULL;
    return data;
}

static char **process_argv(pid_t pid) {
    gsize length = 0;
    g_autofree char *data = read_proc(pid, "cmdline", &length);
    if (!data || !length)
        return NULL;
    GPtrArray *args = g_ptr_array_new();
    for (gsize at = 0; at < length; at += strlen(data + at) + 1)
        g_ptr_array_add(args, g_strdup(data + at));
    g_ptr_array_add(args, NULL);
    return (char **)g_ptr_array_free(args, FALSE);
}

static char *process_env(pid_t pid, const char *key) {
    gsize length = 0;
    g_autofree char *data = read_proc(pid, "environ", &length);
    size_t key_length = strlen(key);
    for (gsize at = 0; data && at < length; at += strlen(data + at) + 1) {
        if (strncmp(data + at, key, key_length) == 0 && data[at + key_length] == '=')
            return g_strdup(data + at + key_length + 1);
    }
    return NULL;
}

static char *process_cwd(pid_t pid) {
    g_autofree char *link = g_strdup_printf("/proc/%d/cwd", (int)pid);
    return g_file_read_link(link, NULL);
}

/* Desktop files name an app by id, StartupWMClass or executable; windows name it by app_id or class. */
static char *resolve_desktop(const char *app, char **argv) {
    if (!app || !*app)
        return NULL;
    g_autofree char *exact = g_strconcat(app, ".desktop", NULL);
    g_autoptr(GDesktopAppInfo) direct = g_desktop_app_info_new(exact);
    if (direct)
        return g_steal_pointer(&exact);
    g_autofree char *program = argv && argv[0] ? g_path_get_basename(argv[0]) : NULL;
    char *found = NULL;
    GList *all = g_app_info_get_all();
    for (GList *l = all; l && !found; l = l->next) {
        GDesktopAppInfo *info = G_DESKTOP_APP_INFO(l->data);
        const char *id = g_app_info_get_id(G_APP_INFO(info));
        const char *wm_class = g_desktop_app_info_get_startup_wm_class(info);
        g_autofree char *base = id ? g_strndup(id, strlen(id) - (g_str_has_suffix(id, ".desktop") ? 8 : 0)) : NULL;
        const char *exec = g_app_info_get_executable(G_APP_INFO(info));
        g_autofree char *exec_base = exec ? g_path_get_basename(exec) : NULL;
        const char *dot = base ? strrchr(base, '.') : NULL;
        if ((wm_class && g_ascii_strcasecmp(wm_class, app) == 0) || (base && g_ascii_strcasecmp(base, app) == 0) ||
            (dot && g_ascii_strcasecmp(dot + 1, app) == 0) ||
            (program && exec_base && g_strcmp0(program, exec_base) == 0 && g_ascii_strcasecmp(program, app) == 0))
            found = g_strdup(id);
    }
    g_list_free_full(all, g_object_unref);
    return found;
}

static bool session_process(char **argv) {
    if (!argv || !argv[0])
        return false;
    g_autofree char *program = g_path_get_basename(argv[0]);
    return g_str_has_prefix(program, "stillo-shell") || g_str_has_prefix(program, "stillo-core") ||
           g_str_equal(program, "Xwayland") || g_str_has_prefix(program, "polkit-");
}

void fg_session_add(FgSession *s, const char *app, pid_t pid, unsigned workspace, FgRect output, FgRect box,
                    FgPlacement placement, FgZone zone, bool minimized) {
    char **argv = pid > 0 ? process_argv(pid) : NULL;
    if (session_process(argv) || (!app && !argv)) {
        g_strfreev(argv);
        return;
    }
    FgSavedWindow *w = append(s);
    w->app = g_strdup(app);
    w->argv = argv;
    w->desktop = resolve_desktop(app, argv);
    w->cwd = pid > 0 ? process_cwd(pid) : NULL;
    w->profile = pid > 0 ? process_env(pid, "STILLO_APP_PROFILE") : NULL;
    w->group = pid > 0 ? (int)pid : -(s->count);
    w->workspace = workspace;
    w->output = output;
    w->box = box;
    w->placement = placement;
    w->zone = zone;
    w->minimized = minimized;
}

static char *serialize(FgSession *s) {
    g_autoptr(GKeyFile) file = g_key_file_new();
    /* Groups are renumbered by first appearance so the text only changes when the session does. */
    GHashTable *numbers = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (int i = 0; i < s->count; ++i) {
        FgSavedWindow *w = &s->windows[i];
        g_autofree char *name = g_strdup_printf("window-%d", i);
        gpointer key = GINT_TO_POINTER(w->group);
        if (!g_hash_table_contains(numbers, key))
            g_hash_table_insert(numbers, key, GINT_TO_POINTER(g_hash_table_size(numbers)));
        g_key_file_set_integer(file, name, "process", GPOINTER_TO_INT(g_hash_table_lookup(numbers, key)));
        if (w->app)
            g_key_file_set_string(file, name, "app", w->app);
        if (w->desktop)
            g_key_file_set_string(file, name, "desktop", w->desktop);
        if (w->argv)
            g_key_file_set_string_list(file, name, "exec", (const char *const *)w->argv, g_strv_length(w->argv));
        if (w->cwd)
            g_key_file_set_string(file, name, "cwd", w->cwd);
        if (w->profile)
            g_key_file_set_string(file, name, "profile", w->profile);
        g_key_file_set_integer(file, name, "workspace", (int)w->workspace + 1);
        int output[] = {w->output.x, w->output.y, w->output.width, w->output.height};
        int box[] = {w->box.x, w->box.y, w->box.width, w->box.height};
        g_key_file_set_integer_list(file, name, "output", output, 4);
        g_key_file_set_integer_list(file, name, "box", box, 4);
        g_key_file_set_string(file, name, "placement", placement_nicks[w->placement]);
        if (w->placement == FG_PLACE_ZONE && w->zone > FG_ZONE_NONE && w->zone < FG_ZONE_COUNT)
            g_key_file_set_string(file, name, "zone", fg_zone_nicks[w->zone]);
        g_key_file_set_boolean(file, name, "minimized", w->minimized);
    }
    g_hash_table_unref(numbers);
    return g_key_file_to_data(file, NULL, NULL);
}

/* The write (with its fsync) runs on one worker thread, so a slow disk never holds a compositor frame.
 * One thread keeps the writes in order; a newer snapshot simply follows an older one. */
static GThreadPool *writer;

static void write_snapshot(gpointer data, gpointer unused) {
    (void)unused;
    g_autofree char *text = data;
    g_autofree char *path = state_path("session.ini");
    g_autofree char *dir = g_path_get_dirname(path);
    g_autoptr(GError) error = NULL;
    if (g_mkdir_with_parents(dir, 0700) != 0 || !g_file_set_contents_full(path, text, -1,
            G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
        g_warning("Could not save the session: %s", error ? error->message : g_strerror(errno));
}

void fg_session_save(FgSession *s) {
    static char *last;
    g_autofree char *frozen = frozen_path();
    if (g_file_test(frozen, G_FILE_TEST_EXISTS))
        return;
    g_autofree char *text = serialize(s);
    if (last && g_str_equal(last, text))
        return;
    if (!writer)
        writer = g_thread_pool_new(write_snapshot, NULL, 1, FALSE, NULL);
    if (writer)
        g_thread_pool_push(writer, g_strdup(text), NULL);
    else
        write_snapshot(g_strdup(text), NULL);
    g_free(last);
    last = g_steal_pointer(&text);
}

void fg_session_flush(void) {
    if (writer)
        g_thread_pool_free(writer, FALSE, TRUE);
    writer = NULL;
}

void fg_session_free(FgSession *s) {
    if (!s)
        return;
    for (int i = 0; i < s->count; ++i) {
        FgSavedWindow *w = &s->windows[i];
        g_free(w->app);
        g_free(w->desktop);
        g_strfreev(w->argv);
        g_free(w->cwd);
        g_free(w->profile);
    }
    g_free(s->windows);
    g_free(s);
}

static bool rect_from(GKeyFile *file, const char *group, const char *key, FgRect *rect) {
    gsize length = 0;
    g_autofree int *values = g_key_file_get_integer_list(file, group, key, &length, NULL);
    if (!values || length != 4 || values[2] <= 0 || values[3] <= 0)
        return false;
    *rect = (FgRect){values[0], values[1], values[2], values[3]};
    return true;
}

static FgSession *load(void) {
    g_autofree char *path = state_path("session.ini");
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL))
        return NULL;
    FgSession *s = fg_session_new();
    gsize count = 0;
    g_auto(GStrv) groups = g_key_file_get_groups(file, &count);
    for (gsize i = 0; i < count; ++i) {
        const char *g = groups[i];
        FgSavedWindow *w = append(s);
        w->app = g_key_file_get_string(file, g, "app", NULL);
        w->desktop = g_key_file_get_string(file, g, "desktop", NULL);
        w->argv = g_key_file_get_string_list(file, g, "exec", NULL, NULL);
        w->cwd = g_key_file_get_string(file, g, "cwd", NULL);
        w->profile = g_key_file_get_string(file, g, "profile", NULL);
        w->group = g_key_file_get_integer(file, g, "process", NULL);
        int workspace = g_key_file_get_integer(file, g, "workspace", NULL);
        w->workspace = (unsigned)CLAMP(workspace, 1, FG_WORKSPACES_MAX) - 1;
        if (!rect_from(file, g, "box", &w->box) || (!w->desktop && !w->argv)) {
            g_free(w->app);
            g_free(w->desktop);
            g_strfreev(w->argv);
            g_free(w->cwd);
            g_free(w->profile);
            s->count--;
            continue;
        }
        if (!rect_from(file, g, "output", &w->output))
            w->output = w->box;
        g_autofree char *placement = g_key_file_get_string(file, g, "placement", NULL);
        w->placement = fg_placement_from_nick(placement);
        g_autofree char *zone = g_key_file_get_string(file, g, "zone", NULL);
        w->zone = zone ? fg_zone_from_nick(zone) : FG_ZONE_NONE;
        if (w->placement == FG_PLACE_ZONE && w->zone == FG_ZONE_NONE)
            w->placement = FG_PLACE_FLOATING;
        w->minimized = g_key_file_get_boolean(file, g, "minimized", NULL);
    }
    s->groups = s->count;
    return s;
}

static void keep_session(gpointer data) {
    setsid(); /* restored apps outlive a crash of the window manager like any other launched app */
    const char *cwd = data;
    if (cwd && chdir(cwd) != 0 && chdir(g_get_home_dir()) != 0)
        _exit(1);
}

static bool launch(const FgSavedWindow *w) {
    g_autoptr(GError) error = NULL;
    /* Apps, terminals in particular, reopen in the folder they were using. */
    const char *cwd = w->cwd && g_file_test(w->cwd, G_FILE_TEST_IS_DIR) ? w->cwd : NULL;
    /* A profile tag "<desktop id>:<profile>" is relaunched by the shell's profile launcher, which recreates
     * the profile's isolation; names may themselves contain ':', so split at the first one only. */
    const char *split = w->profile ? strchr(w->profile, ':') : NULL;
    if (split && split > w->profile && split[1]) {
        g_autofree char *id = g_strndup(w->profile, (gsize)(split - w->profile));
        char *argv[] = {"stillo-shell", "--open-profile", id, (char *)split + 1, NULL};
        g_auto(GStrv) env = g_environ_unsetenv(g_get_environ(), "STILLO_APP_PROFILE");
        if (g_spawn_async(cwd, argv, env, G_SPAWN_SEARCH_PATH, keep_session, NULL, NULL, &error))
            return true;
        g_message("Restoring profile %s failed: %s", w->profile, error->message);
        g_clear_error(&error);
    }
    if (w->desktop) {
        g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(w->desktop);
        if (info) {
            g_autoptr(GAppLaunchContext) context = g_app_launch_context_new();
            if (w->profile)
                g_app_launch_context_setenv(context, "STILLO_APP_PROFILE", w->profile);
            else
                g_app_launch_context_unsetenv(context, "STILLO_APP_PROFILE");
            if (g_desktop_app_info_launch_uris_as_manager(info, NULL, context, G_SPAWN_SEARCH_PATH, keep_session,
                                                          (gpointer)cwd, NULL, NULL, &error))
                return true;
            g_message("Restoring %s from its desktop file failed: %s", w->desktop, error->message);
            g_clear_error(&error);
        }
    }
    if (!w->argv || !w->argv[0])
        return false;
    g_auto(GStrv) env = g_get_environ();
    env = w->profile ? g_environ_setenv(env, "STILLO_APP_PROFILE", w->profile, TRUE)
                     : g_environ_unsetenv(env, "STILLO_APP_PROFILE");
    if (g_spawn_async(cwd ? cwd : g_get_home_dir(), w->argv, env, G_SPAWN_SEARCH_PATH, keep_session, NULL,
                      NULL, &error))
        return true;
    g_message("Restoring %s failed: %s", w->argv[0], error->message);
    return false;
}

FgSession *fg_session_restore_start(void) {
    g_autofree char *frozen = frozen_path();
    unlink(frozen);
    g_autofree char *once = state_path("restore-next");
    bool wanted = g_file_test(once, G_FILE_TEST_EXISTS);
    unlink(once);
    if (!wanted) {
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema =
            source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "restore-session")) {
            g_autoptr(GSettings) prefs = g_settings_new_full(schema, NULL, NULL);
            wanted = g_settings_get_boolean(prefs, "restore-session");
        }
    }
    if (!wanted)
        return NULL;
    FgSession *s = load();
    if (!s || !s->count) {
        fg_session_free(s);
        return NULL;
    }
    s->loaded_at = g_get_monotonic_time();
    GHashTable *launched = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (int i = 0; i < s->count; ++i) {
        gpointer group = GINT_TO_POINTER(s->windows[i].group);
        if (g_hash_table_contains(launched, group))
            continue;
        g_hash_table_add(launched, group);
        if (!launch(&s->windows[i])) /* nothing of ours will open: leave other windows of that app alone */
            for (int j = i; j < s->count; ++j)
                if (s->windows[j].group == s->windows[i].group) s->windows[j].claimed = true;
    }
    g_message("Stillo restoring %d window(s) from %u app(s)", s->count, g_hash_table_size(launched));
    g_hash_table_unref(launched);
    return s;
}

static bool same_app(const FgSavedWindow *w, const char *app) {
    if (!app)
        return false;
    if (w->app && g_ascii_strcasecmp(w->app, app) == 0)
        return true;
    /* An X11 class such as "Mousepad" and a Wayland id such as "org.xfce.mousepad" name the same app. */
    const char *a = w->app ? strrchr(w->app, '.') : NULL, *b = strrchr(app, '.');
    return a && b && g_ascii_strcasecmp(a + 1, b + 1) == 0;
}

const FgSavedWindow *fg_session_claim(FgSession *s, const char *app, pid_t pid) {
    (void)pid;
    if (!s || g_get_monotonic_time() - s->loaded_at > CLAIM_WINDOW_US)
        return NULL;
    for (int i = 0; i < s->count; ++i) {
        FgSavedWindow *w = &s->windows[i];
        if (!w->claimed && same_app(w, app)) {
            w->claimed = true;
            g_message("Stillo restoring a window of %s to its saved place", app);
            return w;
        }
    }
    return NULL;
}

static long long overlap(FgRect a, FgRect b) {
    long long w = MIN(a.x + a.width, b.x + b.width) - MAX(a.x, b.x);
    long long h = MIN(a.y + a.height, b.y + b.height) - MAX(a.y, b.y);
    return w > 0 && h > 0 ? w * h : 0;
}

FgRect fg_session_fit(const FgSavedWindow *w, const FgRect *outputs, int count, FgRect *chosen) {
    FgRect target = w->output;
    int best = -1;
    long long best_overlap = -1;
    for (int i = 0; i < count; ++i) {
        const FgRect *o = &outputs[i];
        if (o->x == w->output.x && o->y == w->output.y && o->width == w->output.width &&
            o->height == w->output.height) {
            best = i;
            break;
        }
        long long shared = overlap(*o, w->output);
        if (shared > best_overlap) {
            best_overlap = shared;
            best = i;
        }
    }
    if (best >= 0)
        target = outputs[best];
    if (chosen)
        *chosen = target;
    /* Keep the window's offset within its monitor, scaled when the monitor changed size. */
    FgRect box = w->box;
    if (target.width != w->output.width || target.height != w->output.height) {
        box.x = w->output.x + (int)((long long)(box.x - w->output.x) * target.width / MAX(1, w->output.width));
        box.y = w->output.y + (int)((long long)(box.y - w->output.y) * target.height / MAX(1, w->output.height));
    }
    box.x += target.x - w->output.x;
    box.y += target.y - w->output.y;
    box.width = MIN(box.width, target.width);
    box.height = MIN(box.height, target.height);
    box.x = CLAMP(box.x, target.x, target.x + target.width - box.width);
    box.y = CLAMP(box.y, target.y, target.y + target.height - box.height);
    return box;
}
