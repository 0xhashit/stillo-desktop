/* Chromium and Electron on machines with two GPUs.
 *
 * On a MacBook Pro 2015 (Intel Iris Pro plus AMD Radeon M370X; 2026-12-15) Chromium on Wayland drew garbled,
 * striped tiles: the browser renders on one GPU and hands the compositor buffers laid out for that GPU, while
 * the compositor reads them on the other one. Chromium through Xwayland (--ozone-platform=x11) draws correctly,
 * because Xwayland and its clients follow the compositor's GPU.
 *
 * At login, on such a machine, Stillo adds that flag to the flags files the Arch launchers of Chromium, Chrome,
 * Brave and Electron apps read, under a marker line. It never adds the flag where the file already names an
 * Ozone platform, removes its own lines when the machine no longer needs them, and does not add them again to a
 * file where the person deleted them (remembered in $XDG_STATE_HOME/stillo/gpu-quirk).
 *
 * STILLO_CHROMIUM_X11=1 or 0 overrides the detection (labs, and a way out if the guess is wrong).
 */
#define _DEFAULT_SOURCE
#include "stillo.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

#define MARKER "# Added by Stillo: this computer has two graphics cards (stillo-gpu-quirk). Delete both lines to undo."
#define FLAG "--ozone-platform=x11"

/* Flags files of the Arch launchers: Chromium, Chrome, Brave, and Electron apps (the electronNN wrappers fall back
 * to electron-flags.conf; VS Code reads code-flags.conf first). A file is written only when its program is there. */
static const struct { const char *file, *program; } flag_files[] = {
    {"chromium-flags.conf", "chromium"},
    {"chrome-flags.conf", "google-chrome-stable"},
    {"brave-flags.conf", "brave"},
    {"electron-flags.conf", NULL}, /* any electron* on PATH */
    {"code-flags.conf", "code"},
};

static const char *const gpu_drivers[] = {"i915", "xe", "amdgpu", "radeon", "nouveau", "nvidia", NULL};

/* GPUs with a render node and a real GPU driver (not vgem or a virtual adapter), under sysfs_root/class/drm. */
int fg_gpu_count(const char *sysfs_root) {
    g_autofree char *drm = g_build_filename(sysfs_root, "class", "drm", NULL);
    g_autoptr(GDir) dir = g_dir_open(drm, 0, NULL);
    if (!dir)
        return 0;
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (!g_str_has_prefix(name, "renderD"))
            continue;
        g_autofree char *device = g_build_filename(drm, name, "device", NULL);
        g_autofree char *driver_link = g_build_filename(device, "driver", NULL);
        g_autofree char *driver = g_file_read_link(driver_link, NULL);
        if (!driver)
            continue;
        g_autofree char *driver_name = g_path_get_basename(driver);
        if (!g_strv_contains(gpu_drivers, driver_name))
            continue;
        g_autofree char *real = realpath(device, NULL);
        g_hash_table_add(seen, g_strdup(real ? real : device));
    }
    return (int)g_hash_table_size(seen);
}

/* A 2D virtio GPU still advertises a render node. On this adapter llvmpipe can
 * present an incomplete frame during a theme change. The first virtio feature
 * is VIRTIO_GPU_F_VIRGL. Leave unknown, accelerated and mixed devices alone. */
bool fg_virtio_2d_only(const char *sysfs_root) {
    g_autofree char *drm = g_build_filename(sysfs_root, "class", "drm", NULL);
    g_autoptr(GDir) cards = g_dir_open(drm, 0, NULL);
    if (!cards) return false;
    bool found = false;
    const char *card;
    while ((card = g_dir_read_name(cards))) {
        if (!g_str_has_prefix(card, "card") || !card[4] || strspn(card + 4, "0123456789") != strlen(card + 4)) continue;
        if (found) return false;
        g_autofree char *device = g_build_filename(drm, card, "device", NULL);
        g_autoptr(GDir) dir = g_dir_open(device, 0, NULL);
        if (!dir) return false;
        const char *child;
        while ((child = g_dir_read_name(dir))) {
            if (!g_str_has_prefix(child, "virtio")) continue;
            g_autofree char *id_path = g_build_filename(device, child, "device", NULL);
            g_autofree char *features = g_build_filename(device, child, "features", NULL);
            g_autofree char *id = NULL, *bits = NULL;
            if (g_file_get_contents(id_path, &id, NULL, NULL) && g_str_equal(g_strstrip(id), "0x0010") &&
                g_file_get_contents(features, &bits, NULL, NULL) && bits[0] == '0') found = true;
        }
        if (!found) return false;
    }
    return found;
}

static gboolean wanted(const char *sysfs_root) {
    const char *forced = g_getenv("STILLO_CHROMIUM_X11");
    if (forced && *forced)
        return g_str_equal(forced, "1");
    return fg_gpu_count(sysfs_root) > 1;
}

static gboolean has_program(const char *program) {
    if (program) {
        g_autofree char *found = g_find_program_in_path(program);
        return found != NULL;
    }
    g_auto(GStrv) dirs = g_strsplit(g_getenv("PATH") ? g_getenv("PATH") : "/usr/bin", ":", -1);
    for (char **d = dirs; *d; d++) {
        g_autoptr(GDir) bin = g_dir_open(*d, 0, NULL);
        const char *name;
        while (bin && (name = g_dir_read_name(bin)))
            if (g_str_has_prefix(name, "electron"))
                return TRUE;
    }
    return FALSE;
}

/* The file's lines without Stillo's marker and the flag line right after it. *had_ours says whether it had them,
 * *names_platform whether some other line picks an Ozone platform. */
static GString *without_ours(const char *text, gboolean *had_ours, gboolean *names_platform) {
    GString *out = g_string_new(NULL);
    g_auto(GStrv) lines = g_strsplit(text ? text : "", "\n", -1);
    *had_ours = *names_platform = FALSE;
    guint n = g_strv_length(lines);
    if (n && !*lines[n - 1]) /* the empty piece after a final newline */
        n--;
    for (guint i = 0; i < n; i++) {
        if (g_str_equal(lines[i], MARKER)) {
            *had_ours = TRUE;
            continue;
        }
        if (i > 0 && g_str_equal(lines[i - 1], MARKER)) {
            g_autofree char *stripped = g_strstrip(g_strdup(lines[i]));
            if (g_str_equal(stripped, FLAG))
                continue;
        }
        g_autofree char *stripped = g_strstrip(g_strdup(lines[i]));
        if (*stripped != '#' && strstr(stripped, "--ozone-platform"))
            *names_platform = TRUE;
        g_string_append(out, lines[i]);
        g_string_append_c(out, '\n');
    }
    return out;
}

/* Adds or removes the flag in each flags file under config_dir; state_dir keeps which files Stillo wrote to.
 * Returns how many files changed. */
int fg_apply_chromium_gpu_quirk(const char *config_dir, const char *state_dir, const char *sysfs_root) {
    gboolean need = wanted(sysfs_root);
    g_autofree char *state_file = g_build_filename(state_dir, "stillo", "gpu-quirk", NULL);
    g_autofree char *state_text = NULL;
    g_file_get_contents(state_file, &state_text, NULL, NULL);
    g_auto(GStrv) written = g_strsplit(state_text ? state_text : "", "\n", -1);
    GString *new_state = g_string_new(NULL);
    int changed = 0;
    for (guint i = 0; i < G_N_ELEMENTS(flag_files); i++) {
        g_autofree char *path = g_build_filename(config_dir, flag_files[i].file, NULL);
        g_autofree char *text = NULL;
        gboolean exists = g_file_get_contents(path, &text, NULL, NULL);
        gboolean had_ours, names_platform;
        g_autoptr(GString) kept = without_ours(text, &had_ours, &names_platform);
        gboolean wrote_before = g_strv_contains((const char *const *)written, flag_files[i].file);
        gboolean add = need && !names_platform && has_program(flag_files[i].program) &&
                       (had_ours || !wrote_before); /* the person deleted our lines: leave it so */
        if (need && (had_ours || wrote_before || add))
            g_string_append_printf(new_state, "%s\n", flag_files[i].file); /* keep remembering it */
        if (add == had_ours)
            continue;
        if (add)
            g_string_append(kept, MARKER "\n" FLAG "\n");
        if (!add && !exists)
            continue;
        g_mkdir_with_parents(config_dir, 0700);
        if (!add && kept->len == 0 && wrote_before) {
            g_remove(path); /* Stillo made this file and nothing else is in it */
        } else if (!g_file_set_contents(path, kept->str, (gssize)kept->len, NULL)) {
            continue;
        }
        changed++;
    }
    g_autofree char *state_parent = g_path_get_dirname(state_file);
    if (new_state->len) {
        g_mkdir_with_parents(state_parent, 0700);
        g_file_set_contents(state_file, new_state->str, (gssize)new_state->len, NULL);
    } else {
        g_remove(state_file);
    }
    g_string_free(new_state, TRUE);
    return changed;
}
