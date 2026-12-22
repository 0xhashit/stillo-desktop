#define _POSIX_C_SOURCE 200809L
#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
#include "plugins.h"

#define BUS "org.stillo.Plugins"
#define INTERFACE "org.stillo.Plugins1"
#define OBJECT "/org/stillo/Plugins"
#define MONITOR "org.stillo.ResourceMonitor"
#define GROUP "Stillo Plugin"
/* Plugin API v1 was released while the desktop was called Fagran. Plugins written then keep working
 * unchanged: their [Fagran Plugin] manifests in fagran/plugins/ are read, they get the FAGRAN_* variables
 * as well, the shell calls their org.fagran interfaces (src/plugins/api.c), and the host also answers as
 * org.fagran.Plugins1. */
#define LEGACY_GROUP "Fagran Plugin"
#define LEGACY_BUS "org.fagran.Plugins"
#define LEGACY_INTERFACE "org.fagran.Plugins1"
#define LEGACY_OBJECT "/org/fagran/Plugins"
static const char *const PLUGIN_DIRS[] = {"stillo", "fagran", NULL};

typedef struct {
    char *id, *name, *description, *directory, *signature, *try_exec, *icon, *runtime;
    char *manifest; /* the .plugin file, passed as STILLO_PLUGIN_MANIFEST so helpers find the defaults */
    char **argv, **provides;
    GPtrArray *shortcuts; /* FgPluginShortcut with owned strings */
    GVariant *settings;   /* aa{sv}: the [Setting <key>] groups, in manifest order */
} Manifest;

/* The helper libraries (stillo.py, stillo.js) are put on each plugin's PYTHONPATH and GJS_PATH. */
#ifndef STILLO_DATA_DIR
#define STILLO_DATA_DIR "/usr/share/stillo"
#endif
#define SDK_DIR STILLO_DATA_DIR "/plugin-sdk"
#ifndef MONITOR_DIR
#define MONITOR_DIR STILLO_DATA_DIR "/resource-monitor"
#endif

typedef struct {
    char *id, *signature, *problem;
    GSubprocess *child;
    guint deadline;
    gboolean stopping;
} Instance;

/* A diagnostic shown in Settings and returned by Diagnostics(): what is wrong and with which file or ID. */
typedef struct {
    char *subject, *severity, *message;
} Problem;

typedef struct {
    void (*callback)(gpointer);
    gpointer data;
} Watcher;

static GSettings *preferences;
static GDBusConnection *bus;
static GPtrArray *watches, *problems, *watchers;
static GHashTable *catalog, *instances, *provider_faults;
static guint pending;

static void changed(void) {
    if (bus) {
        g_dbus_connection_emit_signal(bus, NULL, OBJECT, INTERFACE, "Changed", NULL, NULL);
        g_dbus_connection_emit_signal(bus, NULL, LEGACY_OBJECT, LEGACY_INTERFACE, "Changed", NULL, NULL);
    }
    for (guint n = 0; watchers && n < watchers->len; n++) {
        Watcher *w = g_ptr_array_index(watchers, n);
        w->callback(w->data);
    }
}

static void shortcut_free(gpointer data) {
    FgPluginShortcut *s = data;
    g_free((char *)s->plugin); g_free((char *)s->action); g_free((char *)s->name); g_free((char *)s->binding);
    g_free(s);
}

static void manifest_free(gpointer data) {
    Manifest *m = data;
    g_free(m->id); g_free(m->name); g_free(m->description); g_free(m->directory);
    g_free(m->signature); g_free(m->try_exec); g_strfreev(m->argv); g_strfreev(m->provides);
    g_free(m->icon); g_free(m->runtime); g_free(m->manifest);
    if (m->shortcuts) g_ptr_array_unref(m->shortcuts);
    if (m->settings) g_variant_unref(m->settings);
    g_free(m);
}

static void instance_free(gpointer data) {
    Instance *i = data;
    if (i->deadline) g_source_remove(i->deadline);
    g_clear_object(&i->child);
    g_free(i->id); g_free(i->signature); g_free(i->problem); g_free(i);
}

static void problem_free(gpointer data) {
    Problem *p = data;
    g_free(p->subject); g_free(p->severity); g_free(p->message); g_free(p);
}

static void add_problem(const char *subject, const char *severity, char *message) {
    Problem *p = g_new0(Problem, 1);
    p->subject = g_strdup(subject); p->severity = g_strdup(severity); p->message = message;
    g_ptr_array_add(problems, p);
}

static void set_problem(Instance *i, char *message) {
    g_free(i->problem);
    i->problem = message;
    if (message) g_warning("Plugin %s: %s", i->id, message);
}

static gboolean valid_action(const char *action) {
    if (!*action) return FALSE;
    for (const char *c = action; *c; c++)
        if (!g_ascii_isalnum(*c) && *c != '-' && *c != '_') return FALSE;
    return TRUE;
}

static void read_shortcuts(Manifest *m, GKeyFile *file) {
    m->shortcuts = g_ptr_array_new_with_free_func(shortcut_free);
    char **groups = g_key_file_get_groups(file, NULL);
    for (guint n = 0; groups[n]; n++) {
        if (!g_str_has_prefix(groups[n], "Shortcut ")) continue;
        const char *action = groups[n] + strlen("Shortcut ");
        char *name = g_key_file_get_locale_string(file, groups[n], "Name", NULL, NULL);
        if (!valid_action(action) || !name || !*name) {
            add_problem(m->id, "warning", g_strdup_printf("Ignoring shortcut group [%s]: it needs an action ID made of "
                                                         "letters, digits, - or _, and a Name.", groups[n]));
            g_free(name);
            continue;
        }
        FgPluginShortcut *s = g_new0(FgPluginShortcut, 1);
        s->plugin = g_strdup(m->id); s->action = g_strdup(action); s->name = name;
        char *binding = g_key_file_get_string(file, groups[n], "Binding", NULL);
        s->binding = binding ? binding : g_strdup("");
        g_ptr_array_add(m->shortcuts, s);
    }
    g_strfreev(groups);
}

/* [Setting <key>] groups: options Settings > Plugins shows as a form. The values live in the plugin's own
 * key file (STILLO_PLUGIN_SETTINGS); the helper libraries read it and watch it for changes. */
static void read_settings(Manifest *m, GKeyFile *file) {
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("aa{sv}"));
    char **groups = g_key_file_get_groups(file, NULL);
    for (guint n = 0; groups[n]; n++) {
        if (!g_str_has_prefix(groups[n], "Setting ")) continue;
        const char *key = groups[n] + strlen("Setting ");
        g_autofree char *name = g_key_file_get_locale_string(file, groups[n], "Name", NULL, NULL);
        g_autofree char *type = g_key_file_get_string(file, groups[n], "Type", NULL);
        if (!type) type = g_strdup("text");
        static const char *const types[] = {"boolean", "choice", "text", "number", NULL};
        if (!valid_action(key) || !name || !*name || !g_strv_contains(types, type)) {
            add_problem(m->id, "warning", g_strdup_printf("Ignoring setting group [%s]: it needs a key made of letters, "
                "digits, - or _, a Name, and a Type of boolean, choice, text or number.", groups[n]));
            continue;
        }
        GVariantBuilder entry;
        g_variant_builder_init(&entry, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&entry, "{sv}", "key", g_variant_new_string(key));
        g_variant_builder_add(&entry, "{sv}", "type", g_variant_new_string(type));
        g_variant_builder_add(&entry, "{sv}", "name", g_variant_new_string(name));
        g_autofree char *description = g_key_file_get_locale_string(file, groups[n], "Description", NULL, NULL);
        g_autofree char *fallback = g_key_file_get_string(file, groups[n], "Default", NULL);
        g_variant_builder_add(&entry, "{sv}", "description", g_variant_new_string(description ? description : ""));
        g_variant_builder_add(&entry, "{sv}", "default", g_variant_new_string(fallback ? fallback : ""));
        /* Choices=value:Label;other:Other label. A value without a label is shown as written. */
        g_auto(GStrv) choices = g_key_file_get_locale_string_list(file, groups[n], "Choices", NULL, NULL, NULL);
        if (choices) {
            GVariantBuilder pairs;
            g_variant_builder_init(&pairs, G_VARIANT_TYPE("a(ss)"));
            for (guint c = 0; choices[c]; c++) {
                if (!*choices[c]) continue;
                char *colon = strchr(choices[c], ':');
                g_autofree char *value = colon ? g_strndup(choices[c], colon - choices[c]) : g_strdup(choices[c]);
                g_variant_builder_add(&pairs, "(ss)", value, colon ? colon + 1 : choices[c]);
            }
            g_variant_builder_add(&entry, "{sv}", "choices", g_variant_builder_end(&pairs));
        }
        static const char *const limits[] = {"Min", "Max", "Step", NULL};
        for (guint l = 0; limits[l]; l++) {
            GError *error = NULL;
            double value = g_key_file_get_double(file, groups[n], limits[l], &error);
            if (error) { g_error_free(error); continue; }
            g_autofree char *lower = g_ascii_strdown(limits[l], -1);
            g_variant_builder_add(&entry, "{sv}", lower, g_variant_new_double(value));
        }
        g_autofree char *unit = g_key_file_get_locale_string(file, groups[n], "Unit", NULL, NULL);
        if (unit) g_variant_builder_add(&entry, "{sv}", "unit", g_variant_new_string(unit));
        /* Group= puts the row in a titled group of its own; Placeholder= is grey text in an empty text box. */
        g_autofree char *group = g_key_file_get_locale_string(file, groups[n], "Group", NULL, NULL);
        if (group && *group) g_variant_builder_add(&entry, "{sv}", "group", g_variant_new_string(group));
        g_autofree char *placeholder = g_key_file_get_locale_string(file, groups[n], "Placeholder", NULL, NULL);
        if (placeholder && *placeholder)
            g_variant_builder_add(&entry, "{sv}", "placeholder", g_variant_new_string(placeholder));
        /* List=true: a text value that is a list of words, edited one per row. Check= holds arguments for the
         * plugin's own program, which Settings runs with what was typed before adding it. */
        if (g_str_equal(type, "text") && g_key_file_get_boolean(file, groups[n], "List", NULL)) {
            g_variant_builder_add(&entry, "{sv}", "list", g_variant_new_boolean(TRUE));
            g_autofree char *check = g_key_file_get_string(file, groups[n], "Check", NULL);
            g_auto(GStrv) extra = NULL;
            if (check && *check && m->argv && g_shell_parse_argv(check, NULL, &extra, NULL)) {
                GVariantBuilder command;
                g_variant_builder_init(&command, G_VARIANT_TYPE("as"));
                for (guint a = 0; m->argv[a]; a++) g_variant_builder_add(&command, "s", m->argv[a]);
                for (guint a = 0; extra[a]; a++) g_variant_builder_add(&command, "s", extra[a]);
                g_variant_builder_add(&entry, "{sv}", "check", g_variant_builder_end(&command));
            }
        }
        g_variant_builder_add_value(&list, g_variant_builder_end(&entry));
    }
    g_strfreev(groups);
    m->settings = g_variant_ref_sink(g_variant_builder_end(&list));
}

/* What the plugin is written in, for Settings: from its interpreter or file name. */
static char *guess_runtime(const Manifest *m) {
    const char *program = m->try_exec && *m->try_exec ? m->try_exec : m->argv[0];
    g_autofree char *base = g_path_get_basename(program);
    g_autofree char *entry = g_path_get_basename(m->argv[0]);
    if (g_str_has_prefix(base, "python") || g_str_has_suffix(entry, ".py")) return g_strdup("Python");
    if (g_str_equal(base, "gjs") || g_str_equal(base, "node") || g_str_has_suffix(entry, ".js")) return g_strdup("JavaScript");
    if (g_str_has_suffix(entry, ".sh") || g_str_equal(base, "sh") || g_str_equal(base, "bash")) return g_strdup("Shell");
    return g_strdup("");
}

static char *settings_path(const char *id) {
    g_autofree char *file = g_strconcat(id, ".ini", NULL);
    return g_build_filename(g_get_user_config_dir(), "stillo", "plugins", file, NULL);
}

/* Read one manifest. On failure *reason says what to fix, in words a plugin author can act on. */
static Manifest *read_manifest(const char *dir, const char *entry, char **reason) {
    char *path = g_build_filename(dir, entry, NULL);
    GKeyFile *file = g_key_file_new();
    GError *error = NULL;
    Manifest *m = NULL;
    char *exec = NULL, *expected = NULL;
    if (!g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &error)) {
        *reason = g_strdup_printf("The manifest cannot be read: %s", error->message);
        g_error_free(error);
        goto out;
    }
    const char *group = g_key_file_has_group(file, GROUP) ? GROUP
                      : g_key_file_has_group(file, LEGACY_GROUP) ? LEGACY_GROUP : NULL;
    if (!group) {
        *reason = g_strdup("The manifest has no [" GROUP "] group.");
        goto out;
    }
    int api = g_key_file_get_integer(file, group, "ApiVersion", &error);
    if (error) {
        *reason = g_strdup("ApiVersion is missing or not a whole number.");
        g_clear_error(&error);
        goto out;
    }
    if (api != 1) {
        *reason = api > 1 ? g_strdup_printf("Written for plugin API %d. This version of Stillo supports API 1; "
                                            "update Stillo or install a release of the plugin made for API 1.", api)
                          : g_strdup_printf("ApiVersion %d is not a valid plugin API version.", api);
        goto out;
    }
    m = g_new0(Manifest, 1);
    m->id = g_key_file_get_string(file, group, "Id", NULL);
    m->name = g_key_file_get_locale_string(file, group, "Name", NULL, NULL);
    m->description = g_key_file_get_locale_string(file, group, "Description", NULL, NULL);
    m->try_exec = g_key_file_get_string(file, group, "TryExec", NULL);
    if (!m->description) m->description = g_strdup("");
    exec = g_key_file_get_string(file, group, "Exec", NULL);
    expected = m->id ? g_strconcat(m->id, ".plugin", NULL) : NULL;
    if (!m->id || m->id[0] == ':' || !g_dbus_is_name(m->id))
        *reason = g_strdup("Id must be a reverse-domain name such as org.example.MyPlugin.");
    else if (g_strcmp0(expected, entry) != 0)
        *reason = g_strdup_printf("The file name must match the Id: rename it to %s.", expected);
    else if (g_str_equal(m->id, MONITOR))
        *reason = g_strdup_printf("The Id %s is reserved for the built-in Resource Monitor.", MONITOR);
    else if (!m->name || !*m->name)
        *reason = g_strdup("Name is missing.");
    else if (!exec || !*exec)
        *reason = g_strdup("Exec is missing.");
    else if (!g_shell_parse_argv(exec, NULL, &m->argv, &error)) {
        *reason = g_strdup_printf("Exec cannot be parsed: %s", error->message);
        g_clear_error(&error);
    }
    if (*reason) {
        manifest_free(m);
        m = NULL;
        goto out;
    }
    m->directory = g_strdup(dir);
    m->manifest = g_strdup(path);
    if (!g_path_is_absolute(m->argv[0]) && strchr(m->argv[0], '/')) {
        char *absolute = g_canonicalize_filename(m->argv[0], dir);
        g_free(m->argv[0]); m->argv[0] = absolute;
    }
    /* Optional, additive v1 keys. Unknown capabilities and groups are ignored so newer manifests still load. */
    m->provides = g_key_file_get_string_list(file, group, "Provides", NULL, NULL);
    if (!m->provides) m->provides = g_new0(char *, 1);
    m->icon = g_key_file_get_string(file, group, "Icon", NULL);
    read_shortcuts(m, file);
    read_settings(m, file);
    m->runtime = guess_runtime(m);
    m->signature = g_strjoin("\n", dir, exec, m->try_exec ? m->try_exec : "", NULL);
out:
    if (!m) {
        /* Rescans happen on every directory change; log each distinct problem once. */
        static GHashTable *logged;
        if (!logged) logged = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        char *key = g_strconcat(path, "\n", *reason, NULL);
        if (g_hash_table_add(logged, key)) g_warning("Skipping plugin manifest %s: %s", path, *reason);
    }
    g_free(expected); g_free(exec);
    g_key_file_unref(file); g_free(path);
    return m;
}

static void discover_dir(const char *base, const char *name) {
    char *dir = g_build_filename(base, name, "plugins", NULL);
    GDir *files = g_dir_open(dir, 0, NULL);
    if (files) {
        const char *entry;
        while ((entry = g_dir_read_name(files))) {
            if (!g_str_has_suffix(entry, ".plugin") || entry[0] == '.') continue;
            /* Copies of the plugins Fagran shipped, now shipped under org.stillo IDs. */
            if (g_str_equal(name, "fagran") && (g_str_has_prefix(entry, "org.fagran.example-") ||
                                                g_str_equal(entry, "org.fagran.GitHubAccounts.plugin")))
                continue;
            char *reason = NULL;
            Manifest *m = read_manifest(dir, entry, &reason);
            char *path = g_build_filename(dir, entry, NULL);
            if (!m) add_problem(path, "error", reason);
            else if (g_hash_table_contains(catalog, m->id)) {
                Manifest *kept = g_hash_table_lookup(catalog, m->id);
                add_problem(path, "info", g_strdup_printf("Not used: %s in %s takes precedence.", entry,
                                                          kept->directory ? kept->directory : "the shell"));
                manifest_free(m);
            } else g_hash_table_insert(catalog, m->id, m);
            g_free(path);
        }
        g_dir_close(files);
    }
    g_free(dir);
}

static gboolean enabled(const char *id, char **configured) {
    if (g_str_equal(id, MONITOR)) return g_settings_get_boolean(preferences, "resource-monitor-enabled");
    return g_strv_contains((const gchar *const *)configured, id);
}

static gboolean enforce_stop(gpointer data) {
    Instance *i = data;
    i->deadline = 0;
    if (i->child) g_subprocess_force_exit(i->child);
    return G_SOURCE_REMOVE;
}

static void stop(Instance *i) {
    if (i->stopping || !i->child) return;
    i->stopping = TRUE;
    g_subprocess_send_signal(i->child, SIGTERM);
    i->deadline = g_timeout_add(1400, enforce_stop, i);
}

static gboolean reconcile(gpointer data);

static void schedule(void) {
    if (!pending) pending = g_timeout_add(70, reconcile, NULL);
}

static void child_done(GObject *source, GAsyncResult *result, gpointer data) {
    Instance *i = data;
    GSubprocess *child = G_SUBPROCESS(source);
    g_subprocess_wait_finish(child, result, NULL);
    if (i->deadline) { g_source_remove(i->deadline); i->deadline = 0; }
    if (i->stopping) {
        /* Removing the entry frees the instance, so nothing below may touch it. */
        g_clear_object(&i->child);
        g_hash_table_remove(instances, i->id);
        schedule();
        changed();
        return;
    }
    if (g_subprocess_get_if_signaled(child)) {
        int sig = g_subprocess_get_term_sig(child);
        set_problem(i, g_strdup_printf("Stopped unexpectedly by signal %d (%s). Use Retry, or turn it off and on.",
                                       sig, g_strsignal(sig)));
    } else if (g_subprocess_get_exit_status(child) != 0) {
        set_problem(i, g_strdup_printf("Exited with status %d. Use Retry, or turn it off and on.",
                                       g_subprocess_get_exit_status(child)));
    } else {
        set_problem(i, g_strdup("Exited on its own. Use Retry, or turn it off and on."));
    }
    g_clear_object(&i->child);
    changed();
}

static void child_setup(gpointer parent_pid) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != GPOINTER_TO_INT(parent_pid)) _exit(1);
}

static void start(Manifest *m) {
    Instance *i = g_new0(Instance, 1);
    i->id = g_strdup(m->id); i->signature = g_strdup(m->signature);
    g_hash_table_insert(instances, i->id, i);
    if (m->try_exec && *m->try_exec) {
        char *found = g_find_program_in_path(m->try_exec);
        if (!found) {
            set_problem(i, g_strdup_printf("Needs the program “%s”, which is not installed. Install it, then use Retry.",
                                           m->try_exec));
            return;
        }
        g_free(found);
    }
    GSubprocessLauncher *launch = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    if (m->directory) g_subprocess_launcher_set_cwd(launch, m->directory);
    g_subprocess_launcher_setenv(launch, "STILLO_PLUGIN_ID", m->id, TRUE);
    g_subprocess_launcher_setenv(launch, "STILLO_PLUGIN_API_VERSION", "1", TRUE);
    /* Additive in v1: the plugin's settings file and the helper libraries. */
    g_autofree char *config = settings_path(m->id);
    g_subprocess_launcher_setenv(launch, "STILLO_PLUGIN_SETTINGS", config, TRUE);
    if (m->manifest) g_subprocess_launcher_setenv(launch, "STILLO_PLUGIN_MANIFEST", m->manifest, TRUE);
    g_subprocess_launcher_setenv(launch, "FAGRAN_PLUGIN_ID", m->id, TRUE);
    g_subprocess_launcher_setenv(launch, "FAGRAN_PLUGIN_API_VERSION", "1", TRUE);
    g_subprocess_launcher_setenv(launch, "FAGRAN_PLUGIN_SETTINGS", config, TRUE);
    const char *sdk = g_getenv("STILLO_PLUGIN_SDK");
    if (!sdk || !*sdk) sdk = SDK_DIR;
    static const char *const paths[] = {"PYTHONPATH", "GJS_PATH", NULL};
    for (guint n = 0; paths[n]; n++) {
        const char *old = g_getenv(paths[n]);
        g_autofree char *value = old && *old ? g_strconcat(sdk, ":", old, NULL) : g_strdup(sdk);
        g_subprocess_launcher_setenv(launch, paths[n], value, TRUE);
    }
    g_subprocess_launcher_set_child_setup(launch, child_setup, GINT_TO_POINTER(getpid()), NULL);
    GError *error = NULL;
    i->child = g_subprocess_launcher_spawnv(launch, (const gchar *const *)m->argv, &error);
    g_object_unref(launch);
    if (i->child) g_subprocess_wait_check_async(i->child, NULL, child_done, i);
    else {
        set_problem(i, g_strdup_printf("Could not start: %s", error->message));
        g_error_free(error);
    }
}

static void discover(const char *base) {
    for (guint n = 0; PLUGIN_DIRS[n]; n++) discover_dir(base, PLUGIN_DIRS[n]);
}

/* Stillo Notes' plugin (Quick Note on Super+N, the notes widget) is turned on once, the first time the desktop
 * finds it installed. Notes used to do this only when its window first opened, so on a new system or the live
 * image Super+N did nothing until then. Whoever turns it off later keeps it off: the offer is made once. */
#define NOTES_PLUGIN "org.stillo.NotesDesktop"
static void offer_notes_plugin(void) {
    if (!g_hash_table_contains(catalog, NOTES_PLUGIN)) return;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.notes", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "desktop-integration-offered")) return;
    g_autoptr(GSettings) notes = g_settings_new_full(schema, NULL, NULL);
    if (g_settings_get_boolean(notes, "desktop-integration-offered")) return;
    g_auto(GStrv) ids = g_settings_get_strv(preferences, "enabled-plugins");
    if (!g_strv_contains((const char *const *)ids, NOTES_PLUGIN)) {
        g_autoptr(GStrvBuilder) next = g_strv_builder_new();
        g_strv_builder_addv(next, (const char **)ids);
        g_strv_builder_add(next, NOTES_PLUGIN);
        g_auto(GStrv) list = g_strv_builder_end(next);
        if (!g_settings_set_strv(preferences, "enabled-plugins", (const char *const *)list)) return;
    }
    g_settings_set_boolean(notes, "desktop-integration-offered", TRUE);
}

static gboolean reconcile(gpointer data) {
    (void)data;
    pending = 0;
    g_hash_table_remove_all(catalog);
    g_ptr_array_set_size(problems, 0);
    Manifest *m = g_new0(Manifest, 1);
    m->provides = g_strsplit("top-bar;desktop-widgets", ";", -1);
    m->shortcuts = g_ptr_array_new_with_free_func(shortcut_free);
    m->icon = g_strdup("utilities-system-monitor-symbolic"); m->runtime = g_strdup("C");
    m->id = g_strdup(MONITOR); m->name = g_strdup("Resource Monitor");
    /* Its settings form is described like any plugin's, in a manifest installed with the desktop. */
    m->manifest = g_build_filename(MONITOR_DIR, MONITOR ".plugin", NULL);
    g_autoptr(GKeyFile) form = g_key_file_new();
    if (g_key_file_load_from_file(form, m->manifest, G_KEY_FILE_NONE, NULL)) read_settings(m, form);
    else m->settings = g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("a{sv}"), NULL, 0));
    m->description = g_strdup("Live system resource statistics in the top bar, on the desktop or both.");
    m->argv = g_strsplit("stillo-resource-monitor", " ", -1);
    m->signature = g_strdup(m->argv[0]);
    g_hash_table_insert(catalog, m->id, m);
    discover(g_get_user_data_dir());
    const char *const *system = g_get_system_data_dirs();
    for (guint n = 0; system[n]; n++) discover(system[n]);
    offer_notes_plugin();
    char **ids = g_settings_get_strv(preferences, "enabled-plugins");
    GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, instances);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        Instance *i = value;
        m = g_hash_table_lookup(catalog, i->id);
        if (m && enabled(i->id, ids) && g_str_equal(m->signature, i->signature)) continue;
        if (i->child) stop(i);
        else g_hash_table_iter_remove(&it);
    }
    g_hash_table_iter_init(&it, catalog);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        m = value;
        if (enabled(m->id, ids) && !g_hash_table_contains(instances, m->id)) start(m);
    }
    g_strfreev(ids);
    changed();
    return G_SOURCE_REMOVE;
}

static void pref_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    schedule();
}

static void files_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)monitor; (void)file; (void)other; (void)event; (void)data;
    schedule();
}

static void watch_directory(const char *base, const char *name, gboolean user) {
    char *path = g_build_filename(base, name, "plugins", NULL);
    if (user && g_str_equal(name, PLUGIN_DIRS[0])) g_mkdir_with_parents(path, 0700);
    GFile *dir = g_file_new_for_path(path);
    GFileMonitor *watch = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (watch) {
        g_signal_connect(watch, "changed", G_CALLBACK(files_changed), NULL);
        g_ptr_array_add(watches, watch);
    }
    g_object_unref(dir); g_free(path);
}

static void clear_faults(const char *id) {
    char *prefix = g_strconcat(id, "\n", NULL);
    GHashTableIter it; gpointer key;
    g_hash_table_iter_init(&it, provider_faults);
    while (g_hash_table_iter_next(&it, &key, NULL))
        if (g_str_has_prefix(key, prefix)) g_hash_table_iter_remove(&it);
    g_free(prefix);
}

/* (subject, severity, message): manifests that were skipped or shadowed, plugins that stopped or could not
 * start, and providers that misbehaved. Subjects are plugin IDs, or manifest paths when no ID is usable. */
static GVariant *diagnostics(void) {
    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a(sss)"));
    for (guint n = 0; n < problems->len; n++) {
        Problem *p = g_ptr_array_index(problems, n);
        g_variant_builder_add(&out, "(sss)", p->subject, p->severity, p->message);
    }
    GHashTableIter it; gpointer key, value;
    g_hash_table_iter_init(&it, instances);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        Instance *i = value;
        if (i->problem && !i->child) g_variant_builder_add(&out, "(sss)", i->id, "error", i->problem);
    }
    g_hash_table_iter_init(&it, provider_faults);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        char **parts = g_strsplit(key, "\n", 2);
        g_autofree char *text = g_strdup_printf("Its %s provider: %s", parts[1], (char *)value);
        g_variant_builder_add(&out, "(sss)", parts[0], "warning", text);
        g_strfreev(parts);
    }
    return g_variant_new("(a(sss))", &out);
}

static void method(GDBusConnection *connection, const char *caller, const char *path, const char *iface,
                   const char *name, GVariant *params, GDBusMethodInvocation *call, gpointer data) {
    (void)connection; (void)caller; (void)path; (void)iface; (void)data;
    char **ids = g_settings_get_strv(preferences, "enabled-plugins");
    if (g_str_equal(name, "List")) {
        GVariantBuilder entries;
        g_variant_builder_init(&entries, G_VARIANT_TYPE("a(sssbb)"));
        GList *keys = g_list_sort(g_hash_table_get_keys(catalog), (GCompareFunc)g_strcmp0);
        for (GList *p = keys; p; p = p->next) {
            Manifest *m = g_hash_table_lookup(catalog, p->data);
            Instance *i = g_hash_table_lookup(instances, m->id);
            g_variant_builder_add(&entries, "(sssbb)", m->id, m->name, m->description, enabled(m->id, ids),
                                  i && i->child && !i->stopping);
        }
        g_list_free(keys);
        g_dbus_method_invocation_return_value(call, g_variant_new("(a(sssbb))", &entries));
    } else if (g_str_equal(name, "SetEnabled")) {
        const char *id; gboolean value;
        g_variant_get(params, "(&sb)", &id, &value);
        if (!g_hash_table_contains(catalog, id)) {
            g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown plugin ID");
        } else {
            gboolean saved;
            if (g_str_equal(id, MONITOR)) saved = g_settings_set_boolean(preferences, "resource-monitor-enabled", value);
            else {
                GPtrArray *next = g_ptr_array_new();
                for (guint n = 0; ids[n]; n++) if (!g_str_equal(ids[n], id)) g_ptr_array_add(next, ids[n]);
                if (value) g_ptr_array_add(next, (gpointer)id);
                g_ptr_array_add(next, NULL);
                saved = g_settings_set_strv(preferences, "enabled-plugins", (const gchar *const *)next->pdata);
                g_ptr_array_unref(next);
            }
            if (saved) {
                if (pending) { g_source_remove(pending); pending = 0; }
                reconcile(NULL);
                g_dbus_method_invocation_return_value(call, NULL);
            }
            else g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "Could not save plugin settings");
        }
    } else if (g_str_equal(name, "Providers")) {
        const char *capability;
        g_variant_get(params, "(&s)", &capability);
        char **running = fg_plugins_providers(capability);
        g_dbus_method_invocation_return_value(call, g_variant_new("(^as)", running));
        g_strfreev(running);
    } else if (g_str_equal(name, "Describe")) {
        const char *id;
        g_variant_get(params, "(&s)", &id);
        Manifest *m = g_hash_table_lookup(catalog, id);
        if (!m) {
            g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown plugin ID");
        } else {
            GVariantBuilder info;
            g_variant_builder_init(&info, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&info, "{sv}", "icon", g_variant_new_string(m->icon ? m->icon : ""));
            g_variant_builder_add(&info, "{sv}", "runtime", g_variant_new_string(m->runtime ? m->runtime : ""));
            g_variant_builder_add(&info, "{sv}", "provides", g_variant_new_strv((const char *const *)m->provides, -1));
            g_variant_builder_add(&info, "{sv}", "directory", g_variant_new_string(m->directory ? m->directory : ""));
            g_autofree char *config = settings_path(m->id);
            g_variant_builder_add(&info, "{sv}", "settings-file", g_variant_new_string(config));
            g_variant_builder_add(&info, "{sv}", "settings", m->settings);
            GVariantBuilder keys;
            g_variant_builder_init(&keys, G_VARIANT_TYPE("a(sss)"));
            for (guint n = 0; m->shortcuts && n < m->shortcuts->len; n++) {
                FgPluginShortcut *s = g_ptr_array_index(m->shortcuts, n);
                g_variant_builder_add(&keys, "(sss)", s->action, s->name, s->binding);
            }
            g_variant_builder_add(&info, "{sv}", "shortcuts", g_variant_builder_end(&keys));
            g_dbus_method_invocation_return_value(call, g_variant_new("(a{sv})", &info));
        }
    } else if (g_str_equal(name, "Diagnostics")) {
        g_dbus_method_invocation_return_value(call, diagnostics());
    } else if (g_str_equal(name, "Retry")) {
        const char *id;
        g_variant_get(params, "(&s)", &id);
        Instance *i = g_hash_table_lookup(instances, id);
        if (!i || i->child || i->stopping || !enabled(id, ids)) {
            g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                                          "Only an enabled plugin that has stopped can be retried");
        } else {
            g_hash_table_remove(instances, id);
            clear_faults(id);
            if (pending) { g_source_remove(pending); pending = 0; }
            reconcile(NULL);
            g_dbus_method_invocation_return_value(call, NULL);
        }
    } else {
        schedule();
        g_dbus_method_invocation_return_value(call, NULL);
    }
    g_strfreev(ids);
}

static void host_ready(GDBusConnection *connection, const char *name, gpointer data) {
    (void)name; (void)data;
    bus = connection;
#define HOST_METHODS \
        "<method name='List'><arg type='a(sssbb)' direction='out'/></method>" \
        "<method name='SetEnabled'><arg type='s' direction='in'/><arg type='b' direction='in'/></method>" \
        "<method name='Reload'/><signal name='Changed'/>" \
        /* Additive in v1: explain skipped manifests and stopped plugins, and restart a stopped plugin. */ \
        "<method name='Diagnostics'><arg type='a(sss)' direction='out'/></method>" \
        "<method name='Retry'><arg type='s' direction='in'/></method>" \
        "<method name='Providers'><arg type='s' direction='in'/><arg type='as' direction='out'/></method>" \
        /* Additive in v1: icon, language, capabilities, shortcuts and settings form of one plugin. */ \
        "<method name='Describe'><arg type='s' direction='in'/><arg type='a{sv}' direction='out'/></method>"
    static const char xml[] = "<node><interface name='" INTERFACE "'>" HOST_METHODS "</interface></node>";
    static const char legacy_xml[] = "<node><interface name='" LEGACY_INTERFACE "'>" HOST_METHODS "</interface></node>";
    static const GDBusInterfaceVTable vt = {.method_call = method};
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(xml, NULL);
    GDBusNodeInfo *legacy = g_dbus_node_info_new_for_xml(legacy_xml, NULL);
    GError *error = NULL;
    guint registered = g_dbus_connection_register_object(connection, OBJECT, info->interfaces[0], &vt, NULL, NULL, &error);
    if (registered && !g_dbus_connection_register_object(connection, LEGACY_OBJECT, legacy->interfaces[0], &vt,
                                                         NULL, NULL, NULL))
        g_warning("Plugin host: could not export %s for plugins written for Fagran", LEGACY_OBJECT);
    g_dbus_node_info_unref(info);
    g_dbus_node_info_unref(legacy);
    if (!registered) {
        g_warning("Plugin host: %s", error->message); g_error_free(error); return;
    }
    const char *const *system = g_get_system_data_dirs();
    for (guint d = 0; PLUGIN_DIRS[d]; d++) {
        watch_directory(g_get_user_data_dir(), PLUGIN_DIRS[d], TRUE);
        for (guint n = 0; system[n]; n++) watch_directory(system[n], PLUGIN_DIRS[d], FALSE);
    }
    g_signal_connect(preferences, "changed::enabled-plugins", G_CALLBACK(pref_changed), NULL);
    g_signal_connect(preferences, "changed::resource-monitor-enabled", G_CALLBACK(pref_changed), NULL);
    reconcile(NULL);
}

void fg_plugins_init(void) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    if (!schema) return;
    if (g_settings_schema_has_key(schema, "enabled-plugins") && g_settings_schema_has_key(schema, "resource-monitor-enabled"))
        preferences = g_settings_new_full(schema, NULL, NULL);
    g_settings_schema_unref(schema);
    if (!preferences) return;
    catalog = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, manifest_free);
    problems = g_ptr_array_new_with_free_func(problem_free);
    provider_faults = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    instances = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, instance_free);
    watches = g_ptr_array_new_with_free_func(g_object_unref);
    g_bus_own_name(G_BUS_TYPE_SESSION, BUS, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, NULL, host_ready, NULL, NULL, NULL);
    g_bus_own_name(G_BUS_TYPE_SESSION, LEGACY_BUS, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, NULL, NULL, NULL, NULL, NULL);
}

char **fg_plugins_providers(const char *capability) {
    GPtrArray *out = g_ptr_array_new();
    if (instances) {
        GHashTableIter it; gpointer value;
        g_hash_table_iter_init(&it, instances);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            Instance *i = value;
            Manifest *m = g_hash_table_lookup(catalog, i->id);
            if (m && i->child && !i->stopping && g_strv_contains((const char *const *)m->provides, capability))
                g_ptr_array_add(out, g_strdup(i->id));
        }
    }
    g_ptr_array_add(out, NULL);
    return (char **)g_ptr_array_free(out, FALSE);
}

void fg_plugins_report(const char *id, const char *capability, const char *message) {
    if (!provider_faults) return;
    char *key = g_strconcat(id, "\n", capability, NULL);
    const char *old = g_hash_table_lookup(provider_faults, key);
    if (g_strcmp0(old, message) == 0) { g_free(key); return; }
    if (message) {
        g_warning("Plugin %s %s provider: %s", id, capability, message);
        g_hash_table_replace(provider_faults, key, g_strdup(message));
    } else {
        g_hash_table_remove(provider_faults, key);
        g_free(key);
    }
    changed();
}

GPtrArray *fg_plugins_shortcuts(void) {
    static GPtrArray *list;
    if (list) g_ptr_array_unref(list);
    list = g_ptr_array_new();
    if (!catalog || !preferences) return list;
    char **ids = g_settings_get_strv(preferences, "enabled-plugins");
    GList *keys = g_list_sort(g_hash_table_get_keys(catalog), (GCompareFunc)g_strcmp0);
    for (GList *p = keys; p; p = p->next) {
        Manifest *m = g_hash_table_lookup(catalog, p->data);
        if (!enabled(m->id, ids) || !g_strv_contains((const char *const *)m->provides, "shortcuts")) continue;
        for (guint n = 0; n < m->shortcuts->len; n++) g_ptr_array_add(list, g_ptr_array_index(m->shortcuts, n));
    }
    g_list_free(keys);
    g_strfreev(ids);
    return list;
}

gboolean fg_plugins_offers(const char *id, const char *capability) {
    Manifest *m = catalog && id ? g_hash_table_lookup(catalog, id) : NULL;
    return m && g_strv_contains((const char *const *)m->provides, capability);
}

/* The plugin whose entry process is pid, or one of its ancestors (a plugin started through a shell script). */
char *fg_plugins_for_pid(guint32 pid) {
    if (!instances || !pid) return NULL;
    for (int depth = 0; depth < 4 && pid > 1; depth++) {
        g_autofree char *wanted = g_strdup_printf("%u", pid);
        GHashTableIter it; gpointer value;
        g_hash_table_iter_init(&it, instances);
        while (g_hash_table_iter_next(&it, NULL, &value)) {
            Instance *i = value;
            if (i->child && !i->stopping && g_strcmp0(g_subprocess_get_identifier(i->child), wanted) == 0)
                return g_strdup(i->id);
        }
        g_autofree char *path = g_strdup_printf("/proc/%u/stat", pid), *stat = NULL;
        if (!g_file_get_contents(path, &stat, NULL, NULL)) break;
        const char *close = strrchr(stat, ')'); /* the command name may hold spaces and parentheses */
        unsigned parent = 0;
        if (!close || sscanf(close + 1, " %*c %u", &parent) != 1) break;
        pid = parent;
    }
    return NULL;
}

void fg_plugins_watch(void (*callback)(gpointer), gpointer data) {
    if (!watchers) watchers = g_ptr_array_new_with_free_func(g_free);
    Watcher *w = g_new0(Watcher, 1);
    w->callback = callback; w->data = data;
    g_ptr_array_add(watchers, w);
}
