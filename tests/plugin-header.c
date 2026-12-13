/* stillo-plugin.h: defaults from the manifest, the user's values, writing a value and hearing about a
 * change Settings makes. Runs in a temporary folder; touches nothing of the user's. */
#include "../src/plugins/sdk/stillo-plugin.h"
#include <glib/gstdio.h>
#include <stdio.h>

static int failures;
#define CHECK(what, ok) do { if (!(ok)) { fprintf(stderr, "FAIL %s\n", what); failures++; } } while (0)

static void heard(gpointer data) {
    *(gboolean *)data = TRUE;
}

static gboolean give_up(gpointer loop) {
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static void quit_when_heard(gpointer data) {
    heard(((gpointer *)data)[0]);
    g_main_loop_quit(((gpointer *)data)[1]);
}

int main(void) {
    g_autofree char *dir = g_dir_make_tmp("stillo-plugin-header-XXXXXX", NULL);
    g_autofree char *manifest = g_build_filename(dir, "org.example.test.plugin", NULL);
    g_autofree char *values = g_build_filename(dir, "config", "org.example.test.ini", NULL);
    g_file_set_contents(manifest,
        "[Stillo Plugin]\nApiVersion=1\nId=org.example.test\nName=Test\nExec=true\n\n"
        "[Setting show-cpu]\nType=boolean\nName=CPU\nDefault=true\n\n"
        "[Setting interval]\nType=number\nName=Every\nDefault=2.5\n\n"
        "[Setting style]\nType=choice\nName=Show\nDefault=icons\nChoices=icons:Icons;labels:Labels\n", -1, NULL);
    g_setenv("STILLO_PLUGIN_MANIFEST", manifest, TRUE);
    g_setenv("STILLO_PLUGIN_SETTINGS", values, TRUE);
    g_setenv("STILLO_PLUGIN_ID", "org.example.test", TRUE);

    StilloSettings *s = stillo_settings_new(NULL);
    CHECK("default boolean", stillo_settings_get_boolean(s, "show-cpu"));
    CHECK("default number", stillo_settings_get_number(s, "interval") == 2.5);
    g_autofree char *style = stillo_settings_get_string(s, "style");
    CHECK("default choice", g_strcmp0(style, "icons") == 0);
    CHECK("unknown key", stillo_settings_get_string(s, "missing") == NULL);
    CHECK("nothing chosen yet", !stillo_settings_is_set(s, "style"));
    stillo_settings_set_default(s, "missing", "fallback");
    g_autofree char *fallback = stillo_settings_get_string(s, "missing");
    CHECK("code default", g_strcmp0(fallback, "fallback") == 0);

    CHECK("write creates the folder", stillo_settings_set_string(s, "style", "labels"));
    g_autofree char *chosen = stillo_settings_get_string(s, "style");
    CHECK("value after writing", g_strcmp0(chosen, "labels") == 0 && stillo_settings_is_set(s, "style"));

    /* Settings saves the whole file; the plugin hears about it on its main loop. */
    gboolean got = FALSE;
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    gpointer pair[] = {&got, loop};
    stillo_settings_on_change(s, quit_when_heard, pair);
    g_file_set_contents(values, "[Settings]\nshow-cpu=false\nstyle=labels\n", -1, NULL);
    g_timeout_add_seconds(5, give_up, loop);
    g_main_loop_run(loop);
    CHECK("change heard", got);
    CHECK("new value read", !stillo_settings_get_boolean(s, "show-cpu"));

    /* A file Settings removed (Reset) brings the defaults back. */
    got = FALSE;
    g_remove(values);
    g_timeout_add_seconds(5, give_up, loop);
    g_main_loop_run(loop);
    CHECK("reset heard", got);
    CHECK("defaults again", stillo_settings_get_boolean(s, "show-cpu") && !stillo_settings_is_set(s, "style"));
    (void)heard;

    g_autofree char *config = g_path_get_dirname(values);
    g_rmdir(config);
    g_remove(manifest);
    g_rmdir(dir);
    printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures != 0;
}
