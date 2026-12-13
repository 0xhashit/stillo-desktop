/* One-time move of a person's settings from Fagran, the desktop's former name, to Stillo. It runs at the start
 * of every session and does nothing once there is nothing left to move:
 *   - ~/.config/fagran, ~/.local/share/fagran (plugins) and ~/.local/state/fagran become .../stillo;
 *   - the desktop's dconf database (user-db:fagran) is copied into user-db:stillo with org/fagran paths and
 *     the IDs of the shipped apps, plugins and themes renamed. The old database is left untouched, so going
 *     back to a Fagran package still finds the old settings;
 *   - the desktop-specific mimeapps and xdg-terminals lists are renamed and their app IDs rewritten.
 * Plugins written for Fagran keep their IDs and keep working (see src/plugins/supervisor.c). */
#define _GNU_SOURCE
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include "stillo.h"

/* IDs that were renamed from org.fagran.* to org.stillo.*: shipped apps, schemas, plugins and the monitor. */
static const char *const RENAMED_IDS =
    "Terminal|Settings|Screenshot|desktop|dock|screenshot|ResourceMonitor|GitHubAccounts|"
    "example-keep-awake|example-clock|example-clipboard|example-bookmarks|example-media|example-weather|"
    "example-emoji|example-calculator|example-focus";

/* Rewrite former names in settings text: app and schema IDs, dconf paths, themes and installed data paths. */
char *fg_migrate_text(const char *text) {
    static const struct {
        const char *pattern, *replacement;
    } RULES[] = {
        {"\\[org/fagran(/|\\])", "[org/stillo\\1"},
        {"(^|[^A-Za-z0-9_.-])org\\.fagran\\.(TERMS)(?=$|[^A-Za-z0-9_-])", "\\1org.stillo.\\2"},
        {"'Fagran(-[A-Za-z]+)?'", "'Stillo\\1'"},
        {"/(share|config|state)/fagran/", "/\\1/stillo/"},
        {"/\\.(local/share|config|local/state)/fagran/", "/.\\1/stillo/"},
        {"/backgrounds/fagran/", "/backgrounds/stillo/"},
        {"/Fagran-Day-and-Night\\.xml", "/Stillo-Day-and-Night.xml"},
    };
    char *out = g_strdup(text);
    for (guint n = 0; n < G_N_ELEMENTS(RULES); n++) {
        g_autofree char *pattern = NULL;
        const char *terms = strstr(RULES[n].pattern, "TERMS");
        if (terms)
            pattern = g_strdup_printf("%.*s%s%s", (int)(terms - RULES[n].pattern), RULES[n].pattern, RENAMED_IDS,
                                      terms + strlen("TERMS"));
        g_autoptr(GRegex) re = g_regex_new(pattern ? pattern : RULES[n].pattern, G_REGEX_MULTILINE, 0, NULL);
        if (!re) continue;
        char *next = g_regex_replace(re, out, -1, 0, RULES[n].replacement, 0, NULL);
        if (next) { g_free(out); out = next; }
    }
    return out;
}

static void move_dir(const char *base) {
    g_autofree char *old = g_build_filename(base, "fagran", NULL);
    g_autofree char *new = g_build_filename(base, "stillo", NULL);
    if (!g_file_test(old, G_FILE_TEST_IS_DIR) || g_file_test(old, G_FILE_TEST_IS_SYMLINK) ||
        g_file_test(new, G_FILE_TEST_EXISTS))
        return;
    if (g_rename(old, new) == 0) g_message("Moved %s to %s", old, new);
    else g_warning("Could not move %s to %s: %s", old, new, g_strerror(errno));
}

/* Plugin settings files are named after the plugin ID. */
static void rename_plugin_settings(void) {
    g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "stillo", "plugins", NULL);
    g_autoptr(GDir) files = g_dir_open(dir, 0, NULL);
    if (!files) return;
    const char *entry;
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    while ((entry = g_dir_read_name(files))) g_ptr_array_add(names, g_strdup(entry));
    for (guint n = 0; n < names->len; n++) {
        const char *name = g_ptr_array_index(names, n);
        g_autofree char *quoted = g_strdup_printf("'%s'", name);
        g_autofree char *renamed = fg_migrate_text(quoted);
        if (g_str_equal(quoted, renamed)) continue;
        renamed[strlen(renamed) - 1] = '\0';
        g_autofree char *from = g_build_filename(dir, name, NULL);
        g_autofree char *to = g_build_filename(dir, renamed + 1, NULL);
        if (!g_file_test(to, G_FILE_TEST_EXISTS)) g_rename(from, to);
    }
    g_ptr_array_unref(names);
}

/* ~/.config/fagran-mimeapps.list and fagran-xdg-terminals.list follow XDG_CURRENT_DESKTOP; mimeapps.list
 * may name the former app IDs as defaults. */
static void rewrite_lists(void) {
    const char *config = g_get_user_config_dir();
    static const char *const LISTS[] = {"mimeapps.list", "xdg-terminals.list", NULL};
    for (guint n = 0; LISTS[n]; n++) {
        g_autofree char *old_name = g_strconcat("fagran-", LISTS[n], NULL);
        g_autofree char *new_name = g_strconcat("stillo-", LISTS[n], NULL);
        g_autofree char *old = g_build_filename(config, old_name, NULL);
        g_autofree char *new = g_build_filename(config, new_name, NULL);
        if (g_file_test(old, G_FILE_TEST_IS_REGULAR) && !g_file_test(new, G_FILE_TEST_EXISTS)) g_rename(old, new);
    }
    static const char *const FILES[] = {"mimeapps.list", "stillo-mimeapps.list", "stillo-xdg-terminals.list", NULL};
    for (guint n = 0; FILES[n]; n++) {
        g_autofree char *path = g_build_filename(config, FILES[n], NULL);
        g_autofree char *text = NULL;
        if (!g_file_get_contents(path, &text, NULL, NULL)) continue;
        /* Desktop entry lists are not quoted; the ID rule matches whole names. */
        g_autofree char *renamed = fg_migrate_text(text);
        if (!g_str_equal(text, renamed)) g_file_set_contents(path, renamed, -1, NULL);
    }
}

static gboolean run_dconf(const char *profile, const char *const *args, const char *input, char **output) {
    g_autoptr(GSubprocessLauncher) launch = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE | (input ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0));
    g_subprocess_launcher_setenv(launch, "DCONF_PROFILE", profile, TRUE);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_launcher_spawnv(launch, args, &error);
    g_autofree char *err = NULL;
    if (child && g_subprocess_communicate_utf8(child, input, NULL, output, &err, &error) &&
        g_subprocess_get_successful(child))
        return TRUE;
    g_warning("Settings migration: dconf %s failed: %s", args[1], error ? error->message : err ? err : "error");
    return FALSE;
}

static void migrate_dconf(void) {
    g_autofree char *old_db = g_build_filename(g_get_user_config_dir(), "dconf", "fagran", NULL);
    g_autofree char *new_db = g_build_filename(g_get_user_config_dir(), "dconf", "stillo", NULL);
    if (!g_file_test(old_db, G_FILE_TEST_IS_REGULAR) || g_file_test(new_db, G_FILE_TEST_EXISTS)) return;
    g_autofree char *dconf = g_find_program_in_path("dconf");
    if (!dconf) { g_warning("Settings migration: dconf is not installed"); return; }
    /* Profiles that see only one database each, so nothing from the shared user-db is copied along. */
    g_autofree char *dir = g_dir_make_tmp("stillo-migrate-XXXXXX", NULL);
    if (!dir) return;
    g_autofree char *old_profile = g_build_filename(dir, "fagran", NULL);
    g_autofree char *new_profile = g_build_filename(dir, "stillo", NULL);
    g_file_set_contents(old_profile, "user-db:fagran\n", -1, NULL);
    g_file_set_contents(new_profile, "user-db:stillo\n", -1, NULL);
    g_autofree char *dump = NULL;
    const char *const dump_args[] = {dconf, "dump", "/", NULL};
    const char *const load_args[] = {dconf, "load", "/", NULL};
    if (run_dconf(old_profile, dump_args, NULL, &dump)) {
        g_autofree char *renamed = fg_migrate_text(dump);
        if (run_dconf(new_profile, load_args, renamed, NULL)) g_message("Copied Fagran settings to Stillo");
    }
    g_unlink(old_profile); g_unlink(new_profile); g_rmdir(dir);
}

void fg_migrate_from_fagran(void) {
    move_dir(g_get_user_config_dir());
    move_dir(g_get_user_data_dir());
    move_dir(g_get_user_state_dir());
    rename_plugin_settings();
    rewrite_lists();
    migrate_dconf();
}
