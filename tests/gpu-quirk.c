#define _DEFAULT_SOURCE
/* The Xwayland flag for Chromium and Electron on two-GPU machines (src/core/gpu-quirk.c), in a temporary home
 * with a fake sysfs. */
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/core/stillo.h"

static char *root, *config, *state, *sys;

static void gpu(const char *node, const char *pci, const char *driver) {
    g_autofree char *dev = g_build_filename(sys, "devices", pci, NULL);
    g_autofree char *drv = g_build_filename(sys, "bus", "pci", "drivers", driver, NULL);
    g_mkdir_with_parents(dev, 0700);
    g_mkdir_with_parents(drv, 0700);
    g_autofree char *drv_link = g_build_filename(dev, "driver", NULL);
    g_assert_cmpint(symlink(drv, drv_link), ==, 0);
    g_autofree char *node_dir = g_build_filename(sys, "class", "drm", node, NULL);
    g_mkdir_with_parents(node_dir, 0700);
    g_autofree char *dev_link = g_build_filename(node_dir, "device", NULL);
    g_assert_cmpint(symlink(dev, dev_link), ==, 0);
}

static char *read_flags(const char *name) {
    g_autofree char *path = g_build_filename(config, name, NULL);
    char *text = NULL;
    g_file_get_contents(path, &text, NULL, NULL);
    return text;
}

static void write_flags(const char *name, const char *text) {
    g_autofree char *path = g_build_filename(config, name, NULL);
    g_mkdir_with_parents(config, 0700);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static int count(const char *text, const char *needle) {
    int n = 0;
    for (const char *p = text; p && (p = strstr(p, needle)); p++) n++;
    return n;
}

int main(void) {
    root = g_dir_make_tmp("stillo-gpu-quirk-XXXXXX", NULL);
    config = g_build_filename(root, "config", NULL);
    state = g_build_filename(root, "state", NULL);
    sys = g_build_filename(root, "sys", NULL);
    /* chromium must be found on PATH for its file to be written: a fake one. */
    g_autofree char *bin = g_build_filename(root, "bin", NULL);
    g_mkdir_with_parents(bin, 0700);
    g_autofree char *fake = g_build_filename(bin, "chromium", NULL);
    g_assert_true(g_file_set_contents(fake, "#!/bin/sh\n", -1, NULL));
    g_chmod(fake, 0755);
    g_autofree char *old_path = g_strdup(g_getenv("PATH"));
    g_setenv("PATH", bin, TRUE);
    g_unsetenv("STILLO_CHROMIUM_X11");

    g_assert_false(fg_virtio_2d_only(sys));
    g_autofree char *virtio = g_build_filename(sys, "class/drm/card1/device/virtio0", NULL);
    g_autofree char *id = g_build_filename(virtio, "device", NULL);
    g_autofree char *features = g_build_filename(virtio, "features", NULL);
    g_mkdir_with_parents(virtio, 0700);
    g_assert_true(g_file_set_contents(id, "0x0010\n", -1, NULL));
    g_assert_false(fg_virtio_2d_only(sys));
    g_assert_true(g_file_set_contents(features, "11000000\n", -1, NULL));
    g_assert_false(fg_virtio_2d_only(sys));
    g_assert_true(g_file_set_contents(features, "01000000\n", -1, NULL));
    g_assert_true(fg_virtio_2d_only(sys));
    gpu("card2", "0000:03:00.0", "i915");
    g_assert_false(fg_virtio_2d_only(sys));

    /* One GPU: nothing written. vgem does not count. */
    gpu("renderD128", "0000:00:02.0", "i915");
    gpu("renderD130", "vgem", "vgem");
    g_assert_cmpint(fg_gpu_count(sys), ==, 1);
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 0);
    g_assert_null(read_flags("chromium-flags.conf"));

    /* Two GPUs: the flag goes into the person's existing file, after their own lines; Brave is not installed. */
    gpu("renderD129", "0000:01:00.0", "radeon");
    g_assert_cmpint(fg_gpu_count(sys), ==, 2);
    write_flags("chromium-flags.conf", "--enable-features=Foo\n");
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 1);
    g_autofree char *a = read_flags("chromium-flags.conf");
    g_assert_true(g_str_has_prefix(a, "--enable-features=Foo\n# Added by Stillo"));
    g_assert_true(g_str_has_suffix(a, "\n--ozone-platform=x11\n"));
    g_assert_null(read_flags("brave-flags.conf"));

    /* Again at the next login: unchanged, not doubled. */
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 0);
    g_autofree char *b = read_flags("chromium-flags.conf");
    g_assert_cmpint(count(b, "--ozone-platform=x11"), ==, 1);

    /* The person deletes Stillo's lines: they stay deleted. */
    write_flags("chromium-flags.conf", "--enable-features=Foo\n");
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 0);
    g_autofree char *c = read_flags("chromium-flags.conf");
    g_assert_cmpstr(c, ==, "--enable-features=Foo\n");

    /* A file that already picks a platform is left alone. */
    g_autofree char *state_file = g_build_filename(state, "stillo", "gpu-quirk", NULL);
    g_remove(state_file);
    write_flags("chromium-flags.conf", "--ozone-platform=wayland\n");
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 0);

    /* A file Stillo created is removed when the override says the machine no longer needs it. */
    g_autofree char *cf = g_build_filename(config, "chromium-flags.conf", NULL);
    g_remove(cf);
    g_remove(state_file);
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 1);
    g_assert_nonnull(read_flags("chromium-flags.conf"));
    g_setenv("STILLO_CHROMIUM_X11", "0", TRUE);
    g_assert_cmpint(fg_apply_chromium_gpu_quirk(config, state, sys), ==, 1);
    g_assert_null(read_flags("chromium-flags.conf"));
    g_assert_false(g_file_test(state_file, G_FILE_TEST_EXISTS));

    g_setenv("PATH", old_path, TRUE);
    g_autofree char *cmd = g_strdup_printf("rm -rf '%s'", root);
    g_assert_cmpint(system(cmd), ==, 0);
    return 0;
}
