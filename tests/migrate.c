/* Moving a person's Fagran settings to Stillo (src/core/migrate.c), in a temporary home. */
#include <gio/gio.h>
#include <glib/gstdio.h>
#include "../src/core/stillo.h"

static char *home;

static char *path(const char *relative) {
    return g_build_filename(home, relative, NULL);
}

static void put(const char *relative, const char *text) {
    g_autofree char *file = path(relative);
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    g_assert_true(g_file_set_contents(file, text, -1, NULL));
}

static char *get(const char *relative) {
    g_autofree char *file = path(relative);
    char *text = NULL;
    g_file_get_contents(file, &text, NULL, NULL);
    return text;
}

static void test_text(void) {
    const char *dump =
        "[org/fagran/desktop]\nenabled-plugins=['org.fagran.example-clock', 'org.fagran.compat-fixture', 'org.example.Hi']\n\n"
        "[org/fagran/desktop/keybindings]\nplugin-shortcut-overrides={'org.fagran.example-focus/start': '<Super>f'}\n\n"
        "[org/fagran/dock]\npinned=['org.fagran.Terminal.desktop', 'firefox.desktop', 'org.fagran.Settings.desktop']\n\n"
        "[org/gnome/desktop/interface]\ngtk-theme='Fagran-Dark'\nicon-theme='Papirus'\n\n"
        "[org/fagran/desktop/background]\npicture-uri='file:///usr/share/fagran/backgrounds/Tidal Fold.jpg'\n"
        "dark-uri='file:///home/me/.local/share/fagran/walls/x.jpg'\nother='/home/me/source/fagran/a.png'\n"
        "dynamic='file:///usr/share/backgrounds/fagran/Fagran-Day-and-Night.xml'\n";
    g_autofree char *out = fg_migrate_text(dump);
    g_assert_null(strstr(out, "[org/fagran"));
    g_assert_nonnull(strstr(out, "[org/stillo/desktop/keybindings]"));
    g_assert_nonnull(strstr(out, "'org.stillo.example-clock'"));
    /* A third-party plugin that happens to use the old prefix keeps its ID. */
    g_assert_nonnull(strstr(out, "'org.fagran.compat-fixture'"));
    g_assert_nonnull(strstr(out, "'org.stillo.example-focus/start'"));
    g_assert_nonnull(strstr(out, "['org.stillo.Terminal.desktop', 'firefox.desktop', 'org.stillo.Settings.desktop']"));
    g_assert_nonnull(strstr(out, "gtk-theme='Stillo-Dark'"));
    g_assert_nonnull(strstr(out, "file:///usr/share/stillo/backgrounds/Tidal Fold.jpg"));
    g_assert_nonnull(strstr(out, "/.local/share/stillo/walls/x.jpg"));
    g_assert_nonnull(strstr(out, "'file:///usr/share/backgrounds/stillo/Stillo-Day-and-Night.xml'"));
    /* Unrelated paths that merely contain the word stay. */
    g_assert_nonnull(strstr(out, "/home/me/source/fagran/a.png"));
}

static void test_files(void) {
    put(".config/fagran/displays/profiles.ini", "[a]\n");
    put(".config/fagran/plugins/org.fagran.example-weather.ini", "[Settings]\ncity=Wien\n");
    put(".config/fagran/plugins/org.example.Other.ini", "[Settings]\n");
    put(".local/share/fagran/plugins/org.example.Hello.plugin", "[Fagran Plugin]\n");
    put(".local/state/fagran/clipboard-history.json", "[]");
    put(".config/fagran-mimeapps.list", "[Default Applications]\nx-scheme-handler/terminal=org.fagran.Terminal.desktop\n");
    put(".config/mimeapps.list", "[Default Applications]\ntext/plain=org.gnome.TextEditor.desktop;org.fagran.Terminal.desktop\n");
    put(".config/stillo-xdg-terminals.list", "org.fagran.Terminal.desktop\n");
    fg_migrate_from_fagran();
    g_autofree char *weather = get(".config/stillo/plugins/org.stillo.example-weather.ini");
    g_assert_cmpstr(weather, ==, "[Settings]\ncity=Wien\n");
    g_autofree char *other = get(".config/stillo/plugins/org.example.Other.ini");
    g_assert_nonnull(other);
    g_autofree char *profiles = get(".config/stillo/displays/profiles.ini");
    g_assert_nonnull(profiles);
    g_autofree char *plugin = get(".local/share/stillo/plugins/org.example.Hello.plugin");
    g_assert_nonnull(plugin);
    g_autofree char *history = get(".local/state/stillo/clipboard-history.json");
    g_assert_nonnull(history);
    g_autofree char *gone = path(".config/fagran");
    g_assert_false(g_file_test(gone, G_FILE_TEST_EXISTS));
    g_autofree char *mime = get(".config/stillo-mimeapps.list");
    g_assert_nonnull(strstr(mime, "=org.stillo.Terminal.desktop"));
    g_autofree char *shared = get(".config/mimeapps.list");
    g_assert_nonnull(strstr(shared, ";org.stillo.Terminal.desktop"));
    g_autofree char *terminals = get(".config/stillo-xdg-terminals.list");
    g_assert_cmpstr(terminals, ==, "org.stillo.Terminal.desktop\n");
    /* A second run finds nothing to do and changes nothing. */
    put(".config/fagran/late.ini", "x");
    fg_migrate_from_fagran();
    g_autofree char *late = path(".config/fagran/late.ini");
    g_assert_true(g_file_test(late, G_FILE_TEST_EXISTS));
}

int main(int argc, char **argv) {
    home = g_dir_make_tmp("stillo-migrate-test-XXXXXX", NULL);
    g_autofree char *config = g_build_filename(home, ".config", NULL);
    g_autofree char *data = g_build_filename(home, ".local/share", NULL);
    g_autofree char *state = g_build_filename(home, ".local/state", NULL);
    g_setenv("HOME", home, TRUE);
    g_setenv("XDG_CONFIG_HOME", config, TRUE);
    g_setenv("XDG_DATA_HOME", data, TRUE);
    g_setenv("XDG_STATE_HOME", state, TRUE);
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/migrate/text", test_text);
    g_test_add_func("/migrate/files", test_files);
    int result = g_test_run();
    g_autofree char *quoted = g_shell_quote(home);
    g_autofree char *cleanup = g_strconcat("rm -rf ", quoted, NULL);
    if (system(cleanup) != 0) g_warning("Could not remove %s", home);
    return result;
}
