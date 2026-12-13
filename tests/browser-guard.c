/* Copies of browser login databases taken at login (src/core/browser-guard.c), in a temporary home. */
#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include "../src/core/stillo.h"

static char *home, *config, *state;

static void put(const char *relative, const char *text) {
    g_autofree char *file = g_build_filename(config, relative, NULL);
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    g_assert_true(g_file_set_contents(file, text, -1, NULL));
}

static int count_copies(const char *browser) {
    g_autofree char *store = g_build_filename(state, "stillo", "browser-logins", browser, NULL);
    g_autoptr(GDir) dir = g_dir_open(store, 0, NULL);
    int n = 0;
    const char *name;
    while (dir && (name = g_dir_read_name(dir)))
        n += g_ascii_isdigit(name[0]);
    return n;
}

static char *copied(const char *browser, const char *relative) {
    g_autofree char *store = g_build_filename(state, "stillo", "browser-logins", browser, NULL);
    g_autoptr(GDir) dir = g_dir_open(store, 0, NULL);
    const char *name;
    g_autofree char *best = NULL;
    while (dir && (name = g_dir_read_name(dir)))
        if (g_ascii_isdigit(name[0]) && (!best || strcmp(name, best) > 0)) {
            g_free(best);
            best = g_strdup(name);
        }
    if (!best)
        return NULL;
    g_autofree char *file = g_build_filename(store, best, relative, NULL);
    char *text = NULL;
    g_file_get_contents(file, &text, NULL, NULL);
    return text;
}

static void test_copies(void) {
    put("chromium/Local State", "{}");
    put("chromium/Default/Login Data", "default logins");
    put("chromium/Profile 1/Login Data", "profile one logins");
    put("chromium/Profile 1/Login Data For Account", "account logins");
    put("chromium/Profile 1/Cookies", "not copied");
    put("BraveSoftware/Brave-Browser/Default/Login Data", "brave logins");
    put("google-chrome/Default/Bookmarks", "no logins here");

    g_assert_cmpint(fg_back_up_browser_logins(config, state), ==, 2);
    g_autofree char *one = copied("chromium", "Profile 1/Login Data");
    g_assert_cmpstr(one, ==, "profile one logins");
    g_autofree char *account = copied("chromium", "Profile 1/Login Data For Account");
    g_assert_cmpstr(account, ==, "account logins");
    g_autofree char *local_state = copied("chromium", "Local State");
    g_assert_cmpstr(local_state, ==, "{}");
    g_autofree char *cookies = copied("chromium", "Profile 1/Cookies");
    g_assert_null(cookies);
    g_autofree char *brave = copied("BraveSoftware-Brave-Browser", "Default/Login Data");
    g_assert_cmpstr(brave, ==, "brave logins");
    g_assert_cmpint(count_copies("google-chrome"), ==, 0);

    /* Nothing changed: no new copy. */
    g_assert_cmpint(fg_back_up_browser_logins(config, state), ==, 0);

    /* The copies are private. */
    g_autofree char *top = g_build_filename(state, "stillo", "browser-logins", NULL);
    GStatBuf st;
    g_assert_cmpint(g_stat(top, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0700);
}

static void test_changes_and_pruning(void) {
    /* Twelve older copies; a change adds one and only the newest ten stay. */
    for (int i = 0; i < 12; i++) {
        g_autofree char *old = g_strdup_printf("%s/stillo/browser-logins/chromium/2020-01-%02d_000000/Default", state,
                                               i + 1);
        g_mkdir_with_parents(old, 0700);
    }
    put("chromium/Default/Login Data", "default logins, one more saved");
    g_assert_cmpint(fg_back_up_browser_logins(config, state), ==, 1);
    g_autofree char *now = copied("chromium", "Default/Login Data");
    g_assert_cmpstr(now, ==, "default logins, one more saved");
    g_assert_cmpint(count_copies("chromium"), ==, 10);
    g_autofree char *oldest = g_build_filename(state, "stillo/browser-logins/chromium/2020-01-03_000000", NULL);
    g_assert_false(g_file_test(oldest, G_FILE_TEST_EXISTS));
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    home = g_dir_make_tmp("stillo-browser-guard-XXXXXX", NULL);
    config = g_build_filename(home, ".config", NULL);
    state = g_build_filename(home, ".local", "state", NULL);
    g_test_add_func("/browser-guard/copies", test_copies);
    g_test_add_func("/browser-guard/changes-and-pruning", test_changes_and_pruning);
    int result = g_test_run();
    g_autofree char *cmd = g_strdup_printf("rm -rf '%s'", home);
    if (system(cmd) != 0)
        return 1;
    return result;
}
