/* Display identity, profile matching, mirroring and rollback revalidation.
 * Restoration runs against a fake wlr-randr/xrandr that records its arguments. */
#include "../src/displays/display.h"
#include <glib/gstdio.h>
#include <string.h>

static char *tmp, *log_path;

static void edid(guint8 *e, const char *make, unsigned product, guint32 serial, const char *name) {
    static const guint8 header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    memset(e, 0, 128);
    memcpy(e, header, 8);
    unsigned v = (unsigned)(make[0] - '@') << 10 | (unsigned)(make[1] - '@') << 5 |
                 (unsigned)(make[2] - '@');
    e[8] = v >> 8;
    e[9] = v & 255;
    e[10] = product & 255;
    e[11] = product >> 8;
    memcpy(e + 12, &serial, 4);
    guint8 *d = e + 54;
    d[3] = 0xfc;
    memcpy(d + 5, name, strlen(name));
    d[5 + strlen(name)] = '\n';
}

static void test_edid(void) {
    guint8 e[128];
    edid(e, "DEL", 0xA0C3, 4242, "U2720Q");
    g_autofree char *identity = NULL, *description = NULL;
    display_identity_from_edid(e, sizeof(e), &identity, &description);
    g_assert_cmpstr(identity, ==, "DEL A0C3 U2720Q #4242");
    g_assert_cmpstr(description, ==, "DEL U2720Q");
    g_autofree char *none = NULL;
    e[0] = 1;
    display_identity_from_edid(e, sizeof(e), &none, NULL);
    g_assert_null(none);
}

static DisplayState *two(gboolean wayland, const char *a, const char *ida, const char *b,
                         const char *idb) {
    DisplayState *s = display_state_new(wayland);
    DisplayHead *h = display_add_head(s, a, ida);
    display_add_mode(h, 1920, 1080, 60, TRUE, TRUE);
    display_add_mode(h, 1280, 720, 60, FALSE, FALSE);
    h->enabled = TRUE;
    h = display_add_head(s, b, idb);
    display_add_mode(h, 2560, 1440, 60, TRUE, TRUE);
    display_add_mode(h, 1920, 1080, 75, FALSE, FALSE);
    display_add_mode(h, 1920, 1080, 60, FALSE, FALSE);
    h->enabled = TRUE;
    h->x = 1920;
    display_assign_keys(s);
    return s;
}

static void test_keys(void) {
    DisplayState *s = two(TRUE, "DP-1", "ACME 1 Panel #1", "DP-2", "ACME 1 Panel #1");
    /* Identical panels are told apart by connector. */
    g_assert_cmpstr(((DisplayHead *)s->heads->pdata[0])->key, ==, "ACME 1 Panel #1@DP-1");
    g_assert_cmpstr(((DisplayHead *)s->heads->pdata[1])->key, ==, "ACME 1 Panel #1@DP-2");
    display_free(s);
    s = two(TRUE, "DP-1", NULL, "DP-2", "ACME 2 Wide #9");
    g_assert_cmpstr(((DisplayHead *)s->heads->pdata[0])->key, ==, "@DP-1");
    g_assert_cmpstr(((DisplayHead *)s->heads->pdata[1])->key, ==, "ACME 2 Wide #9");
    display_free(s);
}

static void test_mirror(void) {
    DisplayState *s = two(TRUE, "DP-1", "A", "DP-2", "B");
    g_assert_false(display_is_mirrored(s));
    g_autoptr(GArray) sizes = display_common_sizes(s);
    g_assert_cmpuint(sizes->len, ==, 1);
    g_assert_cmpint(g_array_index(sizes, DisplaySize, 0).width, ==, 1920);
    int mw = 0, mh = 0;
    g_assert_true(display_mirror_size(s, &mw, &mh));
    g_assert_cmpint(mw, ==, 1920);
    g_assert_true(display_mirror(s, 1920, 1080));
    g_assert_true(display_is_mirrored(s));
    DisplayHead *b = s->heads->pdata[1];
    g_assert_cmpfloat(((DisplayMode *)b->modes->pdata[b->current])->refresh, ==, 75);
    g_assert_false(display_mirror(s, 2560, 1440));
    display_extend(s);
    g_assert_false(display_is_mirrored(s));
    g_assert_cmpint(b->x, ==, 1920);
    display_free(s);
}

static void test_revalidate(void) {
    DisplayState *now = display_state_new(FALSE);
    DisplayHead *h = display_add_head(now, "Virtual-1", NULL);
    display_add_mode(h, 1440, 900, 60, TRUE, TRUE);
    g_ptr_array_add(now->stale, g_strdup("Virtual-2"));
    display_assign_keys(now);
    /* Before the change only Virtual-2 was lit; it has since been unplugged. */
    char *before[] = {"xrandr", "--output", "Virtual-1", "--off", "--output", "Virtual-2",
                      "--mode", "1280x800", "--pos", "0x0", NULL};
    g_auto(GStrv) valid = display_revalidate(before, now);
    g_autofree char *joined = g_strjoinv(" ", valid);
    g_assert_cmpstr(joined, ==,
                    "xrandr --output Virtual-1 --off --output Virtual-2 --off "
                    "--output Virtual-1 --auto --pos 0x0");
    char *kept[] = {"xrandr", "--output", "Virtual-1", "--mode", "1440x900", "--pos", "0x0",
                    "--output", "Virtual-2", "--mode", "1280x800", "--pos", "1440x0", NULL};
    g_auto(GStrv) valid2 = display_revalidate(kept, now);
    g_autofree char *joined2 = g_strjoinv(" ", valid2);
    g_assert_cmpstr(joined2, ==,
                    "xrandr --output Virtual-1 --mode 1440x900 --pos 0x0 --output Virtual-2 --off");
    display_free(now);
}

static char *last_command(void) {
    g_autofree char *text = NULL;
    g_assert_true(g_file_get_contents(log_path, &text, NULL, NULL));
    g_auto(GStrv) lines = g_strsplit(g_strstrip(text), "\n", -1);
    return g_strdup(lines[g_strv_length(lines) - 1]);
}

static void test_profile_follows_monitor(void) {
    /* Save with the wide panel on DP-2 to the right and preferred. */
    DisplayState *s = two(TRUE, "DP-1", "ACME 1 Small #1", "DP-2", "ACME 2 Wide #9");
    DisplayHead *wide = s->heads->pdata[1];
    wide->primary = TRUE;
    wide->scale = 1.25;
    g_assert_true(display_save(s, NULL));
    display_free(s);
    /* The same monitors come back on swapped ports. */
    s = two(TRUE, "DP-1", "ACME 2 Wide #9", "DP-2", "ACME 1 Small #1");
    /* two() gave DP-1 the small panel's modes; give it the wide panel's instead. */
    DisplayHead *a = s->heads->pdata[0], *b = s->heads->pdata[1];
    GPtrArray *swap = a->modes;
    a->modes = b->modes;
    b->modes = swap;
    gboolean found = FALSE;
    g_autoptr(GError) error = NULL;
    g_assert_true(display_restore_state(s, &found, &error));
    g_assert_true(found);
    g_autofree char *command = last_command();
    g_assert_cmpstr(command, ==,
                    "--output DP-1 --on --mode 2560x1440@60.000000Hz --pos 1920,0 "
                    "--transform normal --scale 1.25 "
                    "--output DP-2 --on --mode 1920x1080@60.000000Hz --pos 0,0 "
                    "--transform normal --scale 1");
    g_assert_true(a->primary);
    display_free(s);
}

static void test_missing_mode_falls_back(void) {
    DisplayState *s = two(FALSE, "HDMI-1", "X 1 One #1", "HDMI-2", "X 2 Two #2");
    DisplayHead *h = s->heads->pdata[0];
    h->current = 1; /* 1280x720 */
    g_assert_true(display_save(s, NULL));
    display_free(s);
    s = two(FALSE, "HDMI-1", "X 1 One #1", "HDMI-2", "X 2 Two #2");
    h = s->heads->pdata[0];
    g_ptr_array_remove_index(h->modes, 1); /* The panel no longer offers 1280x720. */
    gboolean found;
    g_assert_true(display_restore_state(s, &found, NULL));
    g_assert_true(found);
    g_assert_cmpint(((DisplayMode *)h->modes->pdata[h->current])->width, ==, 1920);
    display_free(s);
}

static void test_identity_lost(void) {
    /* Saved with both identities; the second panel comes back without EDID. */
    DisplayState *s = two(FALSE, "Virtual-1", "RHT 1234 Main", "Virtual-2", "RHT 1234 Side");
    ((DisplayHead *)s->heads->pdata[1])->y = 120;
    g_assert_true(display_save(s, NULL));
    display_free(s);
    s = two(FALSE, "Virtual-1", "RHT 1234 Main", "Virtual-2", NULL);
    gboolean found = FALSE;
    g_assert_true(display_restore_state(s, &found, NULL));
    g_assert_true(found);
    g_assert_cmpint(((DisplayHead *)s->heads->pdata[1])->y, ==, 120);
    display_free(s);
    /* A different panel on that connector next to an unknown one does not match. */
    s = two(FALSE, "Virtual-1", "OTHER 1 Panel", "Virtual-2", NULL);
    g_assert_true(display_restore_state(s, &found, NULL));
    g_assert_false(found);
    display_free(s);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    tmp = g_dir_make_tmp("stillo-displays-XXXXXX", NULL);
    log_path = g_build_filename(tmp, "commands", NULL);
    g_setenv("XDG_CONFIG_HOME", tmp, TRUE);
    g_setenv("XDG_RUNTIME_DIR", tmp, TRUE);
    g_setenv("GSETTINGS_BACKEND", "memory", TRUE);
    g_setenv("GSETTINGS_SCHEMA_DIR", tmp, TRUE);
    g_autofree char *script = g_strdup_printf(
        "#!/bin/sh\n[ \"$1\" = --dryrun ] && exit 0\necho \"$*\" >> '%s'\n", log_path);
    for (int i = 0; i < 2; ++i) {
        g_autofree char *path = g_build_filename(tmp, i ? "xrandr" : "wlr-randr", NULL);
        g_file_set_contents(path, script, -1, NULL);
        g_chmod(path, 0755);
    }
    g_autofree char *path = g_strdup_printf("%s:%s", tmp, g_getenv("PATH"));
    g_setenv("PATH", path, TRUE);
    g_test_add_func("/displays/edid", test_edid);
    g_test_add_func("/displays/keys", test_keys);
    g_test_add_func("/displays/mirror", test_mirror);
    g_test_add_func("/displays/revalidate", test_revalidate);
    g_test_add_func("/displays/profile-follows-monitor", test_profile_follows_monitor);
    g_test_add_func("/displays/missing-mode", test_missing_mode_falls_back);
    g_test_add_func("/displays/identity-lost", test_identity_lost);
    return g_test_run();
}
