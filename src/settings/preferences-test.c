#include "app-preferences.h"

/* Run with the embedded schema, an isolated XDG_CONFIG_HOME and an in-memory desktop backend. */
static const char *schema_id, *key, *app;

static void separate_preferences(void) {
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "stillo", app, "preferences.ini", NULL);
    g_setenv("XDG_CURRENT_DESKTOP", "Stillo:GNOME", TRUE);
    g_assert_true(fg_stillo_session());
    g_autoptr(GSettings) desktop = fg_app_settings(schema_id);
    g_assert_nonnull(desktop);
    g_assert_true(g_settings_set_string(desktop, key, "desktop"));
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

    g_setenv("XDG_CURRENT_DESKTOP", "NotStillo:GNOME", TRUE);
    g_assert_false(fg_stillo_session());
    g_autoptr(GSettings) local = fg_app_settings(schema_id);
    g_autofree char *initial = g_settings_get_string(local, key);
    g_assert_cmpstr(initial, !=, "desktop");
    g_assert_true(g_settings_set_string(local, key, "standalone"));
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
    g_clear_object(&local);
    local = fg_app_settings(schema_id);
    g_autofree char *saved = g_settings_get_string(local, key);
    g_assert_cmpstr(saved, ==, "standalone");

    g_setenv("XDG_CURRENT_DESKTOP", "stillo", TRUE);
    g_autoptr(GSettings) again = fg_app_settings(schema_id);
    g_autofree char *value = g_settings_get_string(again, key);
    g_assert_cmpstr(value, ==, "desktop");
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    g_assert_cmpint(argc, ==, 4);
    schema_id = argv[1];
    key = argv[2];
    app = argv[3];
    g_setenv("GSETTINGS_BACKEND", "memory", TRUE);
    g_test_add_func("/preferences/separate", separate_preferences);
    return g_test_run();
}
