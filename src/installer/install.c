/* Writes a Stillo system from the live image. Refuses to touch a disk unless this process is the live image
 * (or a test named the one target device in STILLO_INSTALL_TARGET), runs as root, and the disk name was typed
 * to confirm it. The disk that holds the running system or the installation media is never accepted. */
#define _GNU_SOURCE /* explicit_bzero, symlink */
#include "install.h"

#include "apps.h"

#include <errno.h>
#include <stdarg.h>
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define ISO_BASE "/run/archiso/bootmnt/stillo"

static GQuark quark(void) {
    return g_quark_from_static_string("stillo-installer");
}

static gboolean fail(GError **error, const char *message) {
    g_set_error_literal(error, quark(), 1, message);
    return FALSE;
}

gboolean install_is_live(void) {
    return g_file_test("/etc/stillo-live", G_FILE_TEST_EXISTS) || g_file_test("/run/archiso", G_FILE_TEST_IS_DIR);
}

static gboolean disk_name_ok(const char *disk) {
    return disk && g_regex_match_simple("^/dev/(nvme[0-9]+n[0-9]+|mmcblk[0-9]+|sd[a-z]+|vd[a-z]+|loop[0-9]+)$", disk, 0, 0);
}

static char *part_path(const char *disk, int number) {
    const char *base = disk + strlen("/dev/");
    if (g_ascii_isdigit(base[strlen(base) - 1]))
        return g_strdup_printf("%sp%d", disk, number);
    return g_strdup_printf("%s%d", disk, number);
}

/* ---- field checks --------------------------------------------------------- */

const char *install_check_username(const char *name) {
    if (!name || !*name)
        return "Choose an account name.";
    if (!g_regex_match_simple("^[a-z_][a-z0-9_-]{0,31}$", name, 0, 0))
        return "Use lowercase letters, digits, - and _, starting with a letter.";
    static const char *const taken[] = {"root", "bin", "daemon", "mail", "ftp", "http", "nobody", "dbus", "polkitd",
                                        "greeter", "live", "systemd-network", "systemd-resolve", NULL};
    for (int i = 0; taken[i]; i++)
        if (g_str_equal(name, taken[i]))
            return "That name belongs to the system. Choose another.";
    return NULL;
}

const char *install_check_hostname(const char *name) {
    if (!name || !*name)
        return "Choose a computer name.";
    if (!g_regex_match_simple("^[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?$", name, 0, 0))
        return "Use letters, digits and -, up to 63 characters.";
    return NULL;
}

const char *install_check_full_name(const char *name) {
    if (name && strpbrk(name, ":,\n\r"))
        return "The full name cannot contain : , or line breaks.";
    return NULL;
}

const char *install_check_password(const char *password, const char *again) {
    if (!password || g_utf8_strlen(password, -1) < 8)
        return "Use at least 8 characters.";
    if (strpbrk(password, "\n\r"))
        return "The password cannot contain line breaks.";
    if (g_strcmp0(password, again) != 0)
        return "The two passwords are not the same.";
    return NULL;
}

/* ---- description ---------------------------------------------------------- */

char **install_describe(const InstallPlan *plan) {
    GPtrArray *lines = g_ptr_array_new();
    const char *disk = plan->disk && *plan->disk ? plan->disk : "the chosen disk";
    g_ptr_array_add(lines, g_strdup_printf("Erase %s and create the partitions for Stillo.", disk));
    if (plan->encrypt)
        g_ptr_array_add(lines, g_strdup("Encrypt the Stillo partition with LUKS2."));
    g_ptr_array_add(lines, g_strdup_printf("Create a %s filesystem.", plan->filesystem ? plan->filesystem : "ext4"));
    if (g_strcmp0(plan->swap, "hibernate") == 0)
        g_ptr_array_add(lines, g_strdup("Add a swap file as large as the memory, for hibernate."));
    else if (g_strcmp0(plan->swap, "none") != 0)
        g_ptr_array_add(lines, g_strdup("Add a swap file of up to 4 GB."));
    g_ptr_array_add(lines, g_strdup("Copy this Stillo system, then create the account and the boot loader."));
    g_ptr_array_add(lines, NULL);
    return (char **)g_ptr_array_free(lines, FALSE);
}

/* ---- commands ------------------------------------------------------------- */

static gboolean run_cmd(GError **error, const char *what, const char *const argv[]) {
    int status = 0;
    GError *spawn = NULL;
    char *err_text = NULL;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL,
                      &err_text, &status, &spawn)) {
        g_set_error(error, quark(), 1, "%s: %s", what, spawn->message);
        g_error_free(spawn);
        return FALSE;
    }
    if (!g_spawn_check_wait_status(status, &spawn)) {
        if (err_text)
            g_strstrip(err_text);
        g_set_error(error, quark(), 1, "%s failed: %s", what, err_text && *err_text ? err_text : spawn->message);
        g_error_free(spawn);
        g_free(err_text);
        return FALSE;
    }
    g_free(err_text);
    return TRUE;
}

static char *output_of(const char *const argv[]) {
    char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out,
                      NULL, &status, NULL) ||
        !g_spawn_check_wait_status(status, NULL)) {
        g_free(out);
        return NULL;
    }
    g_strstrip(out);
    if (!*out) {
        g_free(out);
        return NULL;
    }
    return out;
}

static const char *install_backend(void) {
    static char *value;
    if (!value) {
        const char *args[] = {STILLO_LIBEXEC "/stillo-platform", "packages", NULL};
        value = output_of(args);
        if (!value)
            value = g_strdup("unknown");
    }
    return value;
}

gboolean install_uses_apt(void) {
    return g_str_equal(install_backend(), "apt");
}

static char *parent_disk(const char *source) {
    if (!source || source[0] != '/')
        return NULL;
    const char *argv[] = {"lsblk", "-ndo", "PKNAME", source, NULL};
    g_autofree char *out = output_of(argv);
    if (!out)
        return NULL;
    char *nl = strchr(out, '\n');
    if (nl)
        *nl = '\0';
    /* A partition names its disk; a whole disk (an ISO written to a stick) has no parent. */
    return *out ? g_strdup_printf("/dev/%s", out) : g_strdup(source);
}

static char *disk_of_mount(const char *mountpoint) {
    const char *argv[] = {"findmnt", "-nvo", "SOURCE", "--target", mountpoint, NULL};
    g_autofree char *source = output_of(argv);
    if (!source)
        return NULL;
    /* Device mapper and loop sources have a slave disk; lsblk -s walks down to it. */
    const char *walk[] = {"lsblk", "-nslpo", "NAME,TYPE", source, NULL};
    g_autofree char *tree = output_of(walk);
    if (tree) {
        g_auto(GStrv) lines = g_strsplit(tree, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            g_auto(GStrv) cols = g_strsplit_set(g_strstrip(lines[i]), " \t", 2);
            if (cols[0] && cols[1] && g_str_equal(g_strstrip(cols[1]), "disk"))
                return g_strdup(cols[0]);
        }
    }
    return parent_disk(source);
}

char *install_protected_disk(void) {
    if (g_file_test("/run/live/medium/live/filesystem.squashfs", G_FILE_TEST_IS_REGULAR))
        return disk_of_mount("/run/live/medium");
    if (g_file_test("/run/archiso/bootmnt", G_FILE_TEST_IS_DIR)) {
        char *media = disk_of_mount("/run/archiso/bootmnt");
        if (media)
            return media;
    }
    return disk_of_mount("/");
}

static gboolean disk_in_use(const char *disk) {
    const char *argv[] = {"lsblk", "-nlo", "MOUNTPOINTS", disk, NULL};
    g_autofree char *out = output_of(argv);
    if (!out)
        return FALSE;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        g_strstrip(lines[i]);
        if (*lines[i] && !g_str_has_prefix(lines[i], "/mnt"))
            return TRUE;
    }
    return FALSE;
}

static gboolean target_allowed(const InstallPlan *plan, GError **error) {
    if (!disk_name_ok(plan->disk))
        return fail(error, "Choose a whole disk.");
    const char *allow = g_getenv("STILLO_INSTALL_TARGET");
    if (!install_is_live() && g_strcmp0(allow, plan->disk) != 0)
        return fail(error, "This is not the Stillo installation image, so no disk will be changed.");
    if (geteuid() != 0)
        return fail(error, "Installing needs to run as root.");
    if (g_strcmp0(plan->mode, "erase") != 0)
        return fail(error, "This version installs by erasing the chosen disk.");
    if (g_strcmp0(plan->confirm, plan->disk + strlen("/dev/")) != 0)
        return fail(error, "Type the disk name to confirm it.");
    const char *problem = install_check_username(plan->username);
    if (!problem)
        problem = install_check_hostname(plan->hostname);
    if (!problem)
        problem = install_check_full_name(plan->full_name);
    if (!problem)
        problem = install_check_password(plan->password, plan->password);
    if (!problem && plan->encrypt)
        problem = install_check_password(plan->passphrase, plan->passphrase);
    if (problem)
        return fail(error, problem);
    g_autofree char *protected = install_protected_disk();
    if (protected && g_strcmp0(protected, plan->disk) == 0)
        return fail(error, "That disk holds the installation media or the running system.");
    if (disk_in_use(plan->disk))
        return fail(error, "A partition on that disk is in use. Unmount it first.");
    return TRUE;
}

static GPtrArray *warnings;
static gboolean nvidia_added; /* the NVIDIA driver was installed: keep nouveau out of the initramfs */
static const char *kernel_pkg = "linux-lts"; /* the kernel package the new system keeps: linux-lts or linux */

static void warn(const char *format, ...) G_GNUC_PRINTF(1, 2);
static void warn(const char *format, ...) {
    if (!warnings)
        warnings = g_ptr_array_new_with_free_func(g_free);
    va_list args;
    va_start(args, format);
    char *text = g_strdup_vprintf(format, args);
    va_end(args);
    g_strdelimit(text, "\n", ' ');
    g_ptr_array_add(warnings, text);
}

const char *const *install_warnings(void) {
    if (!warnings)
        warnings = g_ptr_array_new_with_free_func(g_free);
    if (warnings->len == 0 || g_ptr_array_index(warnings, warnings->len - 1) != NULL)
        g_ptr_array_add(warnings, NULL);
    return (const char *const *)warnings->pdata;
}

static void step(void (*progress)(const char *, double, gpointer), gpointer user, const char *text, double fraction) {
    if (progress)
        progress(text, fraction, user);
}

static gboolean write_file(const char *path, const char *text, mode_t mode, GError **error) {
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_autofree char *tmp = g_strdup_printf("%s.tmp", path);
    if (!g_file_set_contents(tmp, text, -1, error))
        return FALSE;
    chmod(tmp, mode);
    if (rename(tmp, path) != 0) {
        g_set_error(error, quark(), 1, "Could not write %s: %s", path, g_strerror(errno));
        return FALSE;
    }
    return TRUE;
}

static gboolean append_file(const char *path, const char *text, GError **error) {
    g_autofree char *old = NULL;
    g_file_get_contents(path, &old, NULL, NULL);
    g_autofree char *joined = g_strconcat(old ? old : "", text, NULL);
    return write_file(path, joined, 0644, error);
}

static char *blkid_uuid(const char *device) {
    const char *argv[] = {"blkid", "-s", "UUID", "-o", "value", device, NULL};
    return output_of(argv);
}

static guint64 memory_bytes(void) {
    g_autofree char *text = NULL;
    if (!g_file_get_contents("/proc/meminfo", &text, NULL, NULL))
        return 4ull << 30;
    const char *line = strstr(text, "MemTotal:");
    return line ? g_ascii_strtoull(line + 9, NULL, 10) * 1024 : 4ull << 30;
}

static void cleanup_mounts(gboolean encrypted) {
    const char *umount[] = {"umount", "--recursive", "/mnt", NULL};
    run_cmd(NULL, "unmount", umount);
    if (encrypted) {
        const char *close[] = {"cryptsetup", "close", "stillo", NULL};
        run_cmd(NULL, "close", close);
    }
}

static gboolean make_swap(const InstallPlan *plan, GError **error) {
    if (!plan->swap || g_str_equal(plan->swap, "none"))
        return TRUE;
    gboolean hibernate = g_str_equal(plan->swap, "hibernate");
    guint64 bytes = hibernate ? memory_bytes() : 4ull << 30;
    /* The copied system is on the disk now: keep at least 2 GB free for updates. On a small disk the swap file
     * shrinks (a quarter of what is free, at least 512 MB) or is left out; hibernate needs its full size. */
    struct statvfs fs;
    if (statvfs("/mnt", &fs) == 0) {
        guint64 free_bytes = (guint64)fs.f_bavail * fs.f_frsize;
        guint64 room = free_bytes > (2ull << 30) ? free_bytes - (2ull << 30) : 0;
        if (hibernate && bytes > room)
            return fail(error, "The disk has no room for a swap file as large as the memory. Choose Swap file or "
                               "None, or a larger disk.");
        if (!hibernate && bytes > free_bytes / 4)
            bytes = free_bytes / 4;
        if (!hibernate && bytes < (512ull << 20)) {
            warn("The disk is small, so Stillo was installed without a swap file.");
            return TRUE;
        }
    }
    guint64 mib = (bytes + (1 << 20) - 1) >> 20;
    g_autofree char *size = g_strdup_printf("%" G_GUINT64_FORMAT "M", mib);
    if (g_strcmp0(plan->filesystem, "btrfs") == 0) {
        /* Btrfs cannot snapshot a subvolume that holds an active swap file, so the swap file gets a subvolume of its
         * own: restore points and update snapshots of / keep working. */
        const char *sub[] = {"btrfs", "subvolume", "create", "/mnt/swap", NULL};
        const char *mk[] = {"btrfs", "filesystem", "mkswapfile", "--size", size, "/mnt/swap/swapfile", NULL};
        if (!run_cmd(error, "Create the swap subvolume", sub) || !run_cmd(error, "Create the swap file", mk))
            return FALSE;
        return append_file("/mnt/etc/fstab", "/swap/swapfile none swap defaults 0 0\n", error);
    } else {
        const char *alloc[] = {"fallocate", "-l", size, "/mnt/swapfile", NULL};
        if (!run_cmd(error, "Create the swap file", alloc))
            return FALSE;
        chmod("/mnt/swapfile", 0600);
        const char *mk[] = {"mkswap", "/mnt/swapfile", NULL};
        if (!run_cmd(error, "Format the swap file", mk))
            return FALSE;
    }
    return append_file("/mnt/etc/fstab", "/swapfile none swap defaults 0 0\n", error);
}

static gboolean console_keymap_exists(const char *root, const char *name) {
    static const char *const dirs[] = {"qwerty", "qwertz", "azerty", "dvorak", "colemak", "bepo", "neo", "fgGIod", "carpalx", "olpc"};
    for (size_t i = 0; i < G_N_ELEMENTS(dirs); i++) {
        g_autofree char *path = g_strdup_printf("%s/usr/share/kbd/keymaps/i386/%s/%s.map.gz", root, dirs[i], name);
        if (g_file_test(path, G_FILE_TEST_EXISTS))
            return TRUE;
    }
    return FALSE;
}

/* The text console (and so the disk passphrase prompt in the initramfs, which reads vconsole.conf) has its own
 * keymap names. systemd's kbd-model-map pairs them with XKB layouts, the table localectl uses: the exact variant
 * first, then the layout's plain entry, then any entry of the layout. A few layouts it leaves out get the
 * console keymap of the same keyboard. Anything else falls back to a keymap named like the layout, then "us". */
char *install_console_keymap(const char *root, const char *layout, const char *variant) {
    /* kbd's plain "de" puts a backslash where the German keyboard has ß, so a passphrase with ß typed on the
     * desktop never matched at the disk prompt; de-latin1 is the keymap that agrees with XKB's "de". */
    static const char *const extra[][2] = {{"de", "de-latin1"}, {"at", "de-latin1"}, {"ch", "sg-latin1"}, {"gb", "uk"},
                                           {"latam", "la-latin1"}};
    const char *want = variant && *variant ? variant : "-";
    g_autofree char *table_path = g_strdup_printf("%s/usr/share/systemd/kbd-model-map", root);
    g_autofree char *table = NULL;
    g_autofree char *exact = NULL, *plain = NULL, *any = NULL;
    if (g_file_get_contents(table_path, &table, NULL, NULL)) {
        g_auto(GStrv) lines = g_strsplit(table, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            if (lines[i][0] == '#')
                continue;
            g_auto(GStrv) f = g_regex_split_simple("\\s+", g_strstrip(lines[i]), 0, 0);
            if (g_strv_length(f) < 4 || !console_keymap_exists(root, f[0]))
                continue;
            g_auto(GStrv) first = g_strsplit(f[1], ",", 2);
            if (g_strcmp0(first[0], layout) != 0)
                continue;
            g_auto(GStrv) first_variant = g_strsplit(f[3], ",", 2);
            if (!exact && g_strcmp0(first_variant[0], want) == 0)
                exact = g_strdup(f[0]);
            /* Among the plain entries, the keymap named like the layout ("it", not "it2") is the usual one. */
            if (g_strcmp0(first_variant[0], "-") == 0 && (!plain || (g_strcmp0(f[0], layout) == 0 && g_strcmp0(plain, layout) != 0))) {
                g_free(plain);
                plain = g_strdup(f[0]);
            }
            if (!any)
                any = g_strdup(f[0]);
        }
    }
    if (exact && *want != '-')
        return g_steal_pointer(&exact);
    for (size_t i = 0; i < G_N_ELEMENTS(extra); i++)
        if (g_strcmp0(extra[i][0], layout) == 0 && console_keymap_exists(root, extra[i][1]))
            return g_strdup(extra[i][1]);
    if (exact)
        return g_steal_pointer(&exact);
    if (plain)
        return g_steal_pointer(&plain);
    if (any)
        return g_steal_pointer(&any);
    return g_strdup(console_keymap_exists(root, layout) ? layout : "us");
}

/* Locale, time zone, keyboard and host name of the copied system. */
static gboolean configure_system(const InstallPlan *plan, GError **error) {
    const char *language = plan->language ? plan->language : "en_US.UTF-8";
    g_autofree char *locale = g_strdup_printf("LANG=%s\n", language);
    g_autofree char *gen = g_strdup_printf("en_US.UTF-8 UTF-8\n%s UTF-8\n", language);
    g_autofree char *host = g_strdup_printf("%s\n", plan->hostname);
    g_autofree char *hosts = g_strdup_printf("127.0.0.1 localhost\n::1 localhost\n127.0.1.1 %s\n", plan->hostname);
    if (!write_file("/mnt/etc/locale.conf", locale, 0644, error) || !write_file("/mnt/etc/locale.gen", gen, 0644, error) ||
        !write_file("/mnt/etc/hostname", host, 0644, error) || !write_file("/mnt/etc/hosts", hosts, 0644, error))
        return FALSE;
    const char *localegen[] = {"arch-chroot", "/mnt", "locale-gen", NULL};
    if (!run_cmd(error, "Generate the language files", localegen))
        return FALSE;

    const char *zone = plan->timezone ? plan->timezone : "Europe/Stockholm";
    if (!g_regex_match_simple("^[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*$", zone, 0, 0))
        return fail(error, "That time zone is not valid.");
    g_autofree char *target = g_strdup_printf("/usr/share/zoneinfo/%s", zone);
    unlink("/mnt/etc/localtime");
    if (symlink(target, "/mnt/etc/localtime") != 0)
        return fail(error, "Could not set the time zone.");

    const char *layout = plan->layout && *plan->layout ? plan->layout : "us";
    const char *variant = plan->variant ? plan->variant : "";
    if (!g_regex_match_simple("^[A-Za-z0-9_()-]*$", layout, 0, 0) || !g_regex_match_simple("^[A-Za-z0-9_()-]*$", variant, 0, 0))
        return fail(error, "That keyboard layout is not valid.");
    /* The text console only knows its own keymap names. Before, only qwerty/ was searched, so German, Swiss,
     * French and every other non-QWERTY layout got "us" at the disk passphrase prompt and on the text console. */
    g_autofree char *keymap = install_console_keymap("/mnt", layout, variant);
    g_autofree char *vconsole = g_strdup_printf("KEYMAP=%s\n", keymap);
    g_autofree char *x11 = g_strdup_printf("Section \"InputClass\"\n    Identifier \"system-keyboard\"\n"
                                           "    MatchIsKeyboard \"on\"\n    Option \"XkbLayout\" \"%s\"\n%s%s%sEndSection\n",
                                           layout, *variant ? "    Option \"XkbVariant\" \"" : "", variant,
                                           *variant ? "\"\n" : "");
    /* Stillo's Wayland session and the login screen take the layout from libxkbcommon's defaults until the
     * person picks layouts in Settings. */
    g_autofree char *env = g_strdup_printf("XKB_DEFAULT_LAYOUT=%s\n%s%s%s", layout, *variant ? "XKB_DEFAULT_VARIANT=" : "",
                                           variant, *variant ? "\n" : "");
    return write_file("/mnt/etc/vconsole.conf", vconsole, 0644, error) &&
           write_file("/mnt/etc/X11/xorg.conf.d/00-keyboard.conf", x11, 0644, error) &&
           append_file("/mnt/etc/environment", env, error);
}

/* The copy is the live image: take out what only the live session needs. */
static void remove_live_parts(void) {
    const char *gone[] = {"/mnt/etc/stillo-live", "/mnt/etc/motd", "/mnt/etc/sudoers.d/live", "/mnt/usr/local/bin/stillo-live-session",
                          "/mnt/usr/local/bin/stillo-live-setup", "/mnt/etc/systemd/system/stillo-live-setup.service",
                          "/mnt/etc/systemd/system/multi-user.target.wants/stillo-live-setup.service",
                          "/mnt/etc/greetd/config.toml", "/mnt/etc/mkinitcpio.conf.d/archiso.conf",
                          "/mnt/usr/local/bin/stillo-live-memory-check",
                          "/mnt/etc/systemd/system/greetd.service.d/stillo-live-memory.conf", NULL};
    for (int i = 0; gone[i]; i++)
        unlink(gone[i]);
    /* An empty machine-id makes systemd create a new one at first boot. */
    g_file_set_contents("/mnt/etc/machine-id", "", 0, NULL);
    const char *userdel[] = {"arch-chroot", "/mnt", "userdel", "-r", "live", NULL};
    run_cmd(NULL, "remove the live account", userdel);
}

static gboolean create_account(const InstallPlan *plan, GError **error) {
    const char *comment = plan->full_name && *plan->full_name ? plan->full_name : plan->username;
    const char *useradd[] = {"arch-chroot", "/mnt", "useradd", "-m", "-G", "wheel", "-s", "/bin/bash", "-c", comment,
                             plan->username, NULL};
    if (!run_cmd(error, "Create the account", useradd))
        return FALSE;
    /* chpasswd reads "name:password" lines; both were checked for line breaks and the name has no colon. */
    g_autofree char *line = g_strdup_printf("%s:%s\n", plan->username, plan->password);
    const char *argv[] = {"arch-chroot", "/mnt", "chpasswd", NULL};
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_SILENCE, error);
    if (!proc)
        return FALSE;
    gboolean ok = g_subprocess_communicate_utf8(proc, line, NULL, NULL, NULL, error) && g_subprocess_wait_check(proc, NULL, error);
    explicit_bzero(line, strlen(line));
    g_object_unref(proc);
    if (!ok)
        return fail(error, "Could not set the password.");
    if (!write_file("/mnt/etc/sudoers.d/wheel", "%wheel ALL=(ALL:ALL) ALL\n", 0440, error))
        return FALSE;
    const char *greeter[] = {"arch-chroot", "/mnt", "stillo-greeter-setup", "enable", NULL};
    if (!run_cmd(error, "Turn on the login screen", greeter))
        return FALSE;
    if (plan->autologin) {
        const char *auto_login[] = {"arch-chroot", "/mnt", "/usr/lib/stillo/stillo-greeter-config", "autologin",
                                    plan->username, "stillo-wayland", NULL};
        if (!run_cmd(error, "Turn on automatic login", auto_login))
            return FALSE;
    }
    return TRUE;
}

/* The copied system's modules directory of kernel_pkg (its pkgbase file names the package), or NULL. */
static char *kernel_modules_dir(void) {
    GDir *dir = g_dir_open("/mnt/usr/lib/modules", 0, NULL);
    if (!dir)
        return NULL;
    char *found = NULL;
    const char *name;
    while (!found && (name = g_dir_read_name(dir))) {
        g_autofree char *base_path = g_build_filename("/mnt/usr/lib/modules", name, "pkgbase", NULL);
        g_autofree char *base = NULL;
        if (g_file_get_contents(base_path, &base, NULL, NULL) && g_str_equal(g_strstrip(base), kernel_pkg))
            found = g_build_filename("/mnt/usr/lib/modules", name, NULL);
    }
    g_dir_close(dir);
    return found;
}

/* The image carries both kernels. Keep the chosen one, remove the other before apps are added (so a whole
 * upgrade does not download it), and note the choice and the update mode for Software Update. */
/* The chosen kernel. The image has only linux-lts; linux ("Latest") is downloaded with the apps, see install_apps. */
static void choose_kernel(const InstallPlan *plan) {
    kernel_pkg = g_strcmp0(plan->kernel, "mainline") == 0 ? "linux" : "linux-lts";
}

/* The kernel is on the disk now, or its download failed: keep one kernel and set up automatic updates for it.
 * The image carries Broadcom's wl (Wi-Fi of older Macs) built for its kernel, as a loose module outside any
 * package. A computer that does not use wl loses it; one that does keeps it until Drivers has installed
 * broadcom-wl-dkms in the next step. */
static void finish_kernel(const InstallPlan *plan) {
    const char *other = g_str_equal(kernel_pkg, "linux") ? "linux-lts" : "linux";
    g_autofree char *modules = kernel_modules_dir();
    if (!modules) {
        warn("The %s kernel could not be downloaded, so Stillo starts with the %s kernel. Choose the other one later "
             "in Settings > Software Update.", kernel_pkg, other);
        kernel_pkg = other;
        other = g_str_equal(kernel_pkg, "linux") ? "linux-lts" : "linux";
    } else {
        const char *query[] = {"arch-chroot", "/mnt", "pacman", "-Qq", other, NULL};
        const char *remove[] = {"arch-chroot", "/mnt", "pacman", "-R", "--noconfirm", other, NULL};
        if (run_cmd(NULL, "check", query) && !run_cmd(NULL, "Remove the other kernel", remove))
            warn("The %s kernel could not be removed; it stays as a second choice in the boot menu.", other);
    }
    if (!g_file_test("/sys/module/wl", G_FILE_TEST_IS_DIR)) {
        const char *drop[] = {"sh", "-c", "for f in /mnt/usr/lib/modules/*/stillo/wl.ko*; do [ -e \"$f\" ] || continue; "
                              "rm -f \"$f\"; v=${f#/mnt/usr/lib/modules/}; v=${v%%/*}; "
                              "rmdir \"/mnt/usr/lib/modules/$v/stillo\" 2>/dev/null; "
                              "[ -f \"/mnt/usr/lib/modules/$v/modules.dep\" ] && arch-chroot /mnt depmod \"$v\"; done; true",
                              NULL};
        run_cmd(NULL, "Remove the unused Broadcom driver", drop);
    }
    unlink("/mnt/etc/modprobe.d/broadcom-wl-dkms.conf");
    const char *updates = plan->updates && g_regex_match_simple("^(off|security|all)$", plan->updates, 0, 0)
                              ? plan->updates : "security";
    g_autofree char *mode = g_strdup_printf("s/^mode=.*/mode=%s/", updates);
    g_autofree char *kernel = g_strdup_printf("s/^kernel=.*/kernel=%s/", g_str_equal(kernel_pkg, "linux") ? "mainline" : "lts");
    const char *sed[] = {"sed", "-i", "-e", mode, "-e", kernel, "/mnt/etc/stillo/updates.conf", NULL};
    if (g_file_test("/mnt/etc/stillo/updates.conf", G_FILE_TEST_EXISTS))
        run_cmd(NULL, "Set up automatic updates", sed);
}

/* A standard initramfs instead of the live image's archiso one; systemd hooks unlock LUKS2 and resume from
 * the swap file through the HibernateLocation EFI variable. */
static gboolean build_initramfs(const InstallPlan *plan, GError **error) {
    g_autofree char *image = g_strdup_printf("/mnt/boot/vmlinuz-%s", kernel_pkg);
    if (!g_file_test(image, G_FILE_TEST_EXISTS)) {
        /* The live image keeps no kernels in /boot; each kernel package also has its image beside its modules. */
        g_autofree char *modules = kernel_modules_dir();
        if (!modules)
            return fail(error, "The kernel was not found in the copied system.");
        g_autofree char *source = g_build_filename(modules, "vmlinuz", NULL);
        const char *cp[] = {"cp", source, image, NULL};
        if (!run_cmd(error, "Copy the kernel", cp))
            return FALSE;
    }
    /* The hooks go into mkinitcpio.conf itself, not a drop-in, so Drivers can add or remove kms there later. Drivers
     * already removed kms when it installed the NVIDIA driver. */
    g_autofree char *conf = NULL;
    g_file_get_contents("/mnt/etc/mkinitcpio.conf", &conf, NULL, NULL);
    g_autoptr(GRegex) hooks_line = g_regex_new("^HOOKS=\\(.*\\)$", G_REGEX_MULTILINE, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    gboolean nvidia = nvidia_added;
    if (conf && g_regex_match(hooks_line, conf, 0, &match)) {
        g_autofree char *old = g_match_info_fetch(match, 0);
        g_auto(GStrv) words = g_strsplit_set(old + 7, " )", -1);
        if (!g_strv_contains((const char *const *)words, "kms"))
            nvidia = TRUE;
    }
    /* plymouth shows the Stillo splash, and asks for the disk passphrase there, so it comes before sd-encrypt. */
    g_autofree char *hooks = g_strdup_printf("HOOKS=(base systemd plymouth autodetect microcode modconf %skeyboard sd-vconsole "
                                             "block %sfilesystems fsck)",
                                             nvidia ? "" : "kms ", plan->encrypt ? "sd-encrypt " : "");
    g_autofree char *new_conf = conf && g_regex_match(hooks_line, conf, 0, NULL)
                                    ? g_regex_replace_literal(hooks_line, conf, -1, 0, hooks, 0, NULL)
                                    : g_strdup_printf("%s\n", hooks);
    /* MacBooks of 2015-2017 have their keyboard on SPI: without these modules early, there is no keyboard to type the
     * disk passphrase with. '?' lets mkinitcpio skip a name a kernel does not have. */
    if (g_file_test("/sys/module/applespi", G_FILE_TEST_IS_DIR)) {
        g_autoptr(GRegex) modules_line = g_regex_new("^MODULES=\\(.*\\)$", G_REGEX_MULTILINE, 0, NULL);
        const char *spi = "MODULES=(applespi? intel_lpss_pci? spi_pxa2xx_platform? spi_pxa2xx_pci?)";
        if (g_regex_match(modules_line, new_conf, 0, NULL)) {
            char *with = g_regex_replace_literal(modules_line, new_conf, -1, 0, spi, 0, NULL);
            g_free(new_conf);
            new_conf = with;
        }
    }
    unlink("/mnt/etc/mkinitcpio.conf.d/stillo.conf");
    g_autofree char *preset = g_strdup_printf(
        "# Written by the Stillo installer.\nALL_kver=\"/boot/vmlinuz-%1$s\"\nPRESETS=('default' 'fallback')\n"
        "default_image=\"/boot/initramfs-%1$s.img\"\nfallback_image=\"/boot/initramfs-%1$s-fallback.img\"\n"
        "fallback_options=\"-S autodetect\"\n",
        kernel_pkg);
    g_autofree char *preset_path = g_strdup_printf("/mnt/etc/mkinitcpio.d/%s.preset", kernel_pkg);
    if (!write_file("/mnt/etc/mkinitcpio.conf", new_conf, 0644, error) ||
        !write_file(preset_path, preset, 0644, error))
        return FALSE;
    const char *mk[] = {"arch-chroot", "/mnt", "mkinitcpio", "-P", NULL};
    return run_cmd(error, "Build the initramfs", mk);
}

#define QUIET_BOOT "quiet splash loglevel=3 rd.udev.log_level=3"

static gboolean install_boot_loader(const InstallPlan *plan, const char *root, const char *mapper, GError **error) {
    g_autofree char *root_uuid = blkid_uuid(root);
    g_autofree char *fs_uuid = blkid_uuid(mapper);
    if (!root_uuid || !fs_uuid)
        return fail(error, "Could not read the new partition's UUID.");
    /* quiet splash: the Stillo splash (Plymouth) instead of boot messages, from the boot loader to the login. */
    g_autofree char *options = plan->encrypt
                                   ? g_strdup_printf("rd.luks.name=%s=stillo root=/dev/mapper/stillo rw %s", root_uuid,
                                                     QUIET_BOOT)
                                   : g_strdup_printf("root=UUID=%s rw %s", fs_uuid, QUIET_BOOT);
    gboolean efi = g_file_test("/sys/firmware/efi", G_FILE_TEST_IS_DIR);
    if (g_strcmp0(plan->bootloader, "grub") == 0 || !efi) {
        /* Stillo's GRUB theme goes on /boot, which GRUB can always read (unlike an encrypted root). Large screens get
         * 1920x1080 or 1280x800 when the firmware offers it, so the menu is not tiny on Retina or 4K panels. */
        g_autofree char *cryptdisk = g_strdup_printf("rd.luks.name=%s=stillo root=/dev/mapper/stillo rw", root_uuid);
        g_autofree char *line = g_strdup_printf(
            "\n# Written by the Stillo installer.\nGRUB_CMDLINE_LINUX=\"%s\"\nGRUB_CMDLINE_LINUX_DEFAULT=\"%s\"\n"
            "GRUB_DISTRIBUTOR=\"Stillo\"\nGRUB_TERMINAL_OUTPUT=gfxterm\nGRUB_GFXMODE=1920x1080,1280x800,auto\n"
            "GRUB_GFXPAYLOAD_LINUX=keep\nGRUB_DISABLE_BOOTNEXT=true\nGRUB_THEME=\"/boot/grub/themes/stillo/theme.txt\"\n",
            plan->encrypt ? cryptdisk : "", QUIET_BOOT);
        /* Comment out the stock lines, so the file holds one setting of each. */
        const char *tidy[] = {"sed", "-i", "-E",
                              "s/^(GRUB_CMDLINE_LINUX|GRUB_CMDLINE_LINUX_DEFAULT|GRUB_DISTRIBUTOR|GRUB_TERMINAL_OUTPUT|"
                              "GRUB_GFXMODE|GRUB_GFXPAYLOAD_LINUX|GRUB_THEME)=/#&/",
                              "/mnt/etc/default/grub", NULL};
        const char *theme[] = {"sh", "-c", "mkdir -p /mnt/boot/grub/themes && rm -rf /mnt/boot/grub/themes/stillo && "
                               "cp -r /mnt/usr/share/grub/themes/stillo /mnt/boot/grub/themes/", NULL};
        if (!run_cmd(error, "Edit the GRUB settings", tidy) || !append_file("/mnt/etc/default/grub", line, error))
            return FALSE;
        if (g_file_test("/mnt/usr/share/grub/themes/stillo/theme.txt", G_FILE_TEST_EXISTS) &&
            !run_cmd(NULL, "Add the Stillo GRUB theme", theme))
            warn("The Stillo GRUB theme could not be copied, so the boot menu uses GRUB's plain look.");
        const char *grub[] = {"arch-chroot", "/mnt", "grub-install", "--target=x86_64-efi", "--efi-directory=/boot",
                              "--bootloader-id=Stillo", NULL};
        const char *bios[] = {"arch-chroot", "/mnt", "grub-install", "--target=i386-pc", plan->disk, NULL};
        const char *cfg[] = {"arch-chroot", "/mnt", "grub-mkconfig", "-o", "/boot/grub/grub.cfg", NULL};
        return run_cmd(error, "Install GRUB", efi ? grub : bios) && run_cmd(error, "Write the GRUB menu", cfg);
    }
    const char *bootctl[] = {"bootctl", "--esp-path=/mnt/boot", "install", NULL};
    if (!run_cmd(error, "Install systemd-boot", bootctl))
        return FALSE;
    /* Entries named after the kernel package; stillo-updates rewrites them from /etc/kernel/cmdline whenever a
     * kernel is installed or removed, so a kernel switch in Settings keeps the menu right. */
    g_autofree char *cmdline = g_strdup_printf("%s\n", options);
    g_autofree char *entry = g_strdup_printf("title Stillo\nlinux /vmlinuz-%1$s\ninitrd /initramfs-%1$s.img\noptions %2$s\n",
                                             kernel_pkg, options);
    g_autofree char *fallback = g_strdup_printf(
        "title Stillo (fallback)\nlinux /vmlinuz-%1$s\ninitrd /initramfs-%1$s-fallback.img\noptions %2$s\n", kernel_pkg, options);
    /* systemd-boot has no themes. Like a Mac, it starts Stillo straight away and shows its menu only while a key is
     * held (Space), so the Stillo splash is the first thing on screen after the firmware. */
    g_autofree char *loader = g_strdup_printf("default stillo-%s.conf\ntimeout 0\nconsole-mode max\n", kernel_pkg);
    g_autofree char *entry_path = g_strdup_printf("/mnt/boot/loader/entries/stillo-%s.conf", kernel_pkg);
    g_autofree char *fallback_path = g_strdup_printf("/mnt/boot/loader/entries/stillo-%s-fallback.conf", kernel_pkg);
    return write_file("/mnt/etc/kernel/cmdline", cmdline, 0644, error) &&
           write_file("/mnt/boot/loader/loader.conf", loader, 0644, error) && write_file(entry_path, entry, 0644, error) &&
           write_file(fallback_path, fallback, 0644, error);
}

/* ---- apps ------------------------------------------------------------------ */


/* The package names of the plan's add or remove list. Items not in the catalog, or on the wrong side of it, are
 * dropped (the window never sends them). */
static GPtrArray *plan_packages(const char *ids, gboolean on_image, GPtrArray **units, GPtrArray **posts) {
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) list = g_strsplit_set(ids ? ids : "", " ,", -1);
    for (int i = 0; list[i]; i++) {
        const AppItem *item = apps_find(list[i]);
        if (!item || item->on_image != on_image || (item->nvidia_only && !apps_have_nvidia()))
            continue;
        g_auto(GStrv) packages = g_strsplit(item->packages, " ", -1);
        for (int j = 0; packages[j]; j++) {
            if (!*packages[j])
                continue;
            /* The NVIDIA kernel module is built for one kernel: nvidia-open for linux, nvidia-open-lts for
             * linux-lts. Software Update swaps them when the kernel changes later. */
            if (g_str_equal(packages[j], "nvidia-open") && g_str_equal(kernel_pkg, "linux-lts"))
                g_ptr_array_add(names, g_strdup("nvidia-open-lts"));
            else
                g_ptr_array_add(names, g_strdup(packages[j]));
        }
        if (units && item->units) {
            g_auto(GStrv) each = g_strsplit(item->units, " ", -1);
            for (int j = 0; each[j]; j++)
                if (*each[j])
                    g_ptr_array_add(*units, g_strdup(each[j]));
        }
        if (posts && item->post)
            g_ptr_array_add(*posts, g_strdup(item->post));
        if (g_str_equal(item->id, "nvidia-open"))
            nvidia_added = TRUE;
    }
    return names;
}

/* Drivers (stillo-drivers) installs what this computer's hardware needs: the graphics driver, firmware, VM guest
 * tools. It needs fresh package lists and a whole upgrade first, never a partial one. Offline, it offers them after
 * the first start instead. */
static void install_drivers(void (*progress)(const char *, double, gpointer), gpointer user) {
    if (!g_file_test("/mnt/usr/lib/stillo/stillo-drivers", G_FILE_TEST_EXISTS))
        return;
    step(progress, user, "Adding drivers for this computer", 0.84);
    GError *error = NULL;
    const char *upgrade[] = {"arch-chroot", "/mnt", "pacman", "-Syu", "--needed", "--noconfirm", NULL};
    const char *drivers[] = {"arch-chroot", "/mnt", "/usr/lib/stillo/stillo-drivers", "recommended", NULL};
    if (!run_cmd(&error, "Download the package lists", upgrade) || !run_cmd(&error, "Add drivers", drivers)) {
        g_autofree char *reason = install_pacman_reason(error->message);
        warn("Additional drivers could not be installed. %s. After startup, try again in Settings > Drivers.", reason);
        g_clear_error(&error);
    }
    const char *wl[] = {"arch-chroot", "/mnt", "pacman", "-Qq", "broadcom-wl", NULL};
    const char *wl_dkms[] = {"arch-chroot", "/mnt", "pacman", "-Qq", "broadcom-wl-dkms", NULL};
    if (g_file_test("/sys/module/wl", G_FILE_TEST_IS_DIR)) {
        if (run_cmd(NULL, "check", wl) || run_cmd(NULL, "check", wl_dkms)) {
            /* The package's own wl replaces the image's copy, and its block on the open drivers applies. */
            const char *drop[] = {"sh", "-c", "rm -f /mnt/usr/lib/modules/*/stillo/wl.ko*; "
                                  "for d in /mnt/usr/lib/modules/*/; do [ -f \"$d/modules.dep\" ] && "
                                  "arch-chroot /mnt depmod \"$(basename \"$d\")\"; done; true", NULL};
            run_cmd(NULL, "Remove the image's Broadcom driver", drop);
        } else {
            warn("This computer's Wi-Fi uses the image's Broadcom driver, which lasts only until the next kernel "
                 "update. Install Broadcom Wi-Fi in Settings > Drivers while you are online.");
        }
    }
}

static gboolean chroot_pacman(GError **error, const char *what, const char *const *options, GPtrArray *names) {
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, "arch-chroot");
    g_ptr_array_add(argv, "/mnt");
    g_ptr_array_add(argv, "pacman");
    for (int i = 0; options[i]; i++)
        g_ptr_array_add(argv, (char *)options[i]);
    for (guint i = 0; i < names->len; i++)
        g_ptr_array_add(argv, names->pdata[i]);
    g_ptr_array_add(argv, NULL);
    gboolean ok = run_cmd(error, what, (const char *const *)argv->pdata);
    g_ptr_array_free(argv, TRUE);
    return ok;
}

/* An offline pacman can report the same DNS failure for hundreds of mirrors.
 * Keep distinct errors, including the final cause, without flooding the UI. */
char *install_pacman_reason(const char *message) {
    g_auto(GStrv) lines = g_strsplit(message ? message : "", "\n", -1);
    const char *first = NULL, *last = NULL;
    gboolean offline = FALSE;
    for (int i = 0; lines[i]; i++) {
        char *at = strstr(lines[i], "error: ");
        if (strstr(lines[i], "Could not resolve host") || strstr(lines[i], "Temporary failure in name resolution") ||
            strstr(lines[i], "Network is unreachable")) {
            offline = TRUE;
            continue;
        }
        if (!at)
            continue;
        const char *reason = g_strstrip(at + 7);
        if (!*reason || (offline && g_str_has_prefix(reason, "failed to synchronize all databases")))
            continue;
        if (!first)
            first = reason;
        last = reason;
    }
    if (!first && offline)
        return g_strdup("Stillo could not reach the package mirrors. Check your internet connection");
    if (!first) {
        int n = g_strv_length(lines);
        while (n > 0 && !*g_strstrip(lines[n - 1]))
            n--;
        last = n > 0 ? lines[n - 1] : "pacman failed";
        /* yay and makepkg start their lines with arrows. */
        while (*last == '-' || *last == '=' || *last == '>' || *last == ' ')
            last++;
        first = *last ? last : "pacman failed";
        last = first;
    }
    g_autofree char *summary = strcmp(first, last) ? g_strconcat(first, ". ", last, NULL) : NULL;
    char *text = g_utf8_make_valid(summary ? summary : first, -1);
    g_strdelimit(text, "\r", ' ');
    /* Keep both ends of a long diagnostic within 320 bytes, including the ellipsis. */
    size_t len = strlen(text);
    if (len > 320) {
        char *end = g_utf8_find_prev_char(text, text + 159);
        char *tail = g_utf8_find_next_char(text + len - 160, NULL);
        memmove(end + 3, tail, strlen(tail) + 1);
        memcpy(end, "…", 3);
    }
    return text;
}

static char *joined(GPtrArray *names) {
    g_ptr_array_add(names, NULL);
    char *text = g_strjoinv(", ", (char **)names->pdata);
    g_ptr_array_remove_index(names, names->len - 1);
    return text;
}

/* The AUR names of the plan's downloaded apps. */
static GPtrArray *plan_aur(const char *ids) {
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) list = g_strsplit_set(ids ? ids : "", " ,", -1);
    for (int i = 0; list[i]; i++) {
        const AppItem *item = apps_find(list[i]);
        if (!item || item->on_image || !item->aur || (item->nvidia_only && !apps_have_nvidia()))
            continue;
        g_auto(GStrv) each = g_strsplit(item->aur, " ", -1);
        for (int j = 0; each[j]; j++)
            if (*each[j])
                g_ptr_array_add(names, g_strdup(each[j]));
    }
    return names;
}

static gboolean run_yay(GError **error, const InstallPlan *plan, GPtrArray *names) {
    g_autofree char *home = g_strdup_printf("HOME=/home/%s", plan->username);
    g_autofree char *who = g_strdup_printf("USER=%s", plan->username);
    g_autofree char *logname = g_strdup_printf("LOGNAME=%s", plan->username);
    GPtrArray *argv = g_ptr_array_new();
    const char *head[] = {"arch-chroot", "/mnt", "runuser", "-u", plan->username, "--", "env", home, who, logname,
                          "yay", "-S", "--needed", "--noconfirm", "--answerclean", "None", "--answerdiff", "None",
                          "--answeredit", "None", "--removemake", "--cleanafter", NULL};
    for (int i = 0; head[i]; i++)
        g_ptr_array_add(argv, (char *)head[i]);
    for (guint i = 0; i < names->len; i++)
        g_ptr_array_add(argv, names->pdata[i]);
    g_ptr_array_add(argv, NULL);
    gboolean ok = run_cmd(error, "Build apps from the AUR", (const char *const *)argv->pdata);
    g_ptr_array_free(argv, TRUE);
    return ok;
}

/* AUR packages are built by yay as the new account, as makepkg refuses to run as root. pacman steps inside yay use
 * sudo, which a drop-in lets through without a password only while this runs. The drop-in also skips sudo's PAM
 * session, so pam_systemd does not ask the live system's logind for a session for a process in the chroot. */
static void install_aur(const InstallPlan *plan, GPtrArray *names) {
    /* sudo uses the last rule that matches, and drop-ins are read in name order: zz- comes after the stock wheel
     * rule, which asks for the password. */
    const char *sudoers = "/mnt/etc/sudoers.d/zz-stillo-installer-aur";
    g_autofree char *rule = g_strdup_printf("Defaults:%s !pam_session\n%s ALL=(ALL:ALL) NOPASSWD: ALL\n",
                                         plan->username, plan->username);
    GError *error = NULL;
    if (!write_file(sudoers, rule, 0440, &error)) {
        g_autofree char *list = joined(names);
        warn("Could not build %s from the AUR: %s", list, error->message);
        g_clear_error(&error);
        return;
    }
    if (!run_yay(&error, plan, names)) {
        g_clear_error(&error);
        /* One broken package stops the whole build; try them one at a time to keep the others. */
        for (guint i = 0; i < names->len; i++) {
            GPtrArray one = {.pdata = &names->pdata[i], .len = 1};
            if (!run_yay(&error, plan, &one)) {
                g_autofree char *reason = install_pacman_reason(error->message);
                warn("Could not build %s from the AUR: %s", (char *)names->pdata[i], reason);
                g_clear_error(&error);
            }
        }
    }
    unlink(sudoers);
    g_autofree char *cache = g_strdup_printf("/mnt/home/%s/.cache/yay", plan->username);
    const char *rm[] = {"rm", "-rf", "--", cache, NULL};
    run_cmd(NULL, "Clean up", rm);
}

/* The copied system gets its own pacman keyring, then leaves out and adds apps. Nothing here stops the
 * installation: what fails is reported as a warning. */
static void install_apps(const InstallPlan *plan, void (*progress)(const char *, double, gpointer), gpointer user) {
    const char *init[] = {"arch-chroot", "/mnt", "pacman-key", "--init", NULL};
    const char *populate[] = {"arch-chroot", "/mnt", "pacman-key", "--populate", "archlinux", NULL};
    GError *error = NULL;
    if (!run_cmd(&error, "Set up the package keyring", init) || !run_cmd(&error, "Add the Arch Linux keys", populate)) {
        warn("Updates need a package keyring. Run  sudo pacman-key --init && sudo pacman-key --populate  (%s)",
             error->message);
        g_clear_error(&error);
    }

    g_autoptr(GPtrArray) gone = plan_packages(plan->remove, TRUE, NULL, NULL);
    g_autoptr(GPtrArray) installed = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < gone->len; i++) {
        const char *query[] = {"arch-chroot", "/mnt", "pacman", "-Qq", gone->pdata[i], NULL};
        if (run_cmd(NULL, "check", query))
            g_ptr_array_add(installed, g_strdup(gone->pdata[i]));
    }
    if (installed->len) {
        step(progress, user, "Leaving out apps", 0.74);
        const char *options[] = {"-Rns", "--noconfirm", NULL};
        if (!chroot_pacman(&error, "Leave out apps", options, installed)) {
            /* One app another one needs stops the whole removal; try them one at a time. */
            g_clear_error(&error);
            for (guint i = 0; i < installed->len; i++) {
                GPtrArray one = {.pdata = &installed->pdata[i], .len = 1};
                if (!chroot_pacman(NULL, "Leave out an app", options, &one))
                    warn("%s was kept: another program needs it.", (char *)installed->pdata[i]);
            }
        }
    }

    g_autoptr(GPtrArray) units = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) posts = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) add = plan_packages(plan->add, FALSE, &units, &posts);
    g_autoptr(GPtrArray) aur = plan_aur(plan->add);
    g_autoptr(GPtrArray) wanted = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) words = g_strsplit_set(plan->extra ? plan->extra : "", " ,\t", -1);
    for (int i = 0; words[i]; i++) {
        if (!*words[i])
            continue;
        if (apps_valid_package_name(words[i]) && wanted->len < 64)
            g_ptr_array_add(wanted, g_strdup(words[i]));
        else
            warn("%s is not a package name, so it was not installed.", words[i]);
    }
    /* Downloaded only when needed, to keep the image small: the Latest kernel, and the Chinese, Japanese and Korean
     * fonts for those languages. */
    g_autofree char *modules = kernel_modules_dir();
    if (!modules)
        g_ptr_array_add(add, g_strdup(kernel_pkg));
    if (plan->language && g_regex_match_simple("^(zh|ja|ko)_", plan->language, 0, 0))
        g_ptr_array_add(add, g_strdup("noto-fonts-cjk"));
    if (add->len == 0 && wanted->len == 0 && aur->len == 0)
        return;
    step(progress, user, "Downloading apps", 0.76);
    /* Fresh package lists first, so each extra name can be sorted: a repository package or group, or else an AUR
     * package. */
    const char *sync[] = {"arch-chroot", "/mnt", "pacman", "-Sy", "--noconfirm", NULL};
    if (!run_cmd(&error, "Download the package lists", sync)) {
        g_autofree char *reason = install_pacman_reason(error->message);
        warn("Could not download apps. Check the internet connection, then install them later. (%s)", reason);
        g_clear_error(&error);
        nvidia_added = FALSE;
        return;
    }
    g_autoptr(GPtrArray) extra = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < wanted->len; i++) {
        const char *info[] = {"arch-chroot", "/mnt", "pacman", "-Si", wanted->pdata[i], NULL};
        const char *group[] = {"arch-chroot", "/mnt", "pacman", "-Sg", wanted->pdata[i], NULL};
        if (run_cmd(NULL, "check", info) || run_cmd(NULL, "check", group))
            g_ptr_array_add(extra, g_strdup(wanted->pdata[i]));
        else
            g_ptr_array_add(aur, g_strdup(wanted->pdata[i]));
    }
    /* -Syu: Arch supports only whole upgrades, so the copied system is brought up to date with the new apps. It runs
     * even with only AUR apps, whose build dependencies must not land on an older system. */
    const char *options[] = {"-Syu", "--needed", "--noconfirm", NULL};
    g_autoptr(GPtrArray) all = g_ptr_array_new();
    for (guint i = 0; i < add->len; i++)
        g_ptr_array_add(all, add->pdata[i]);
    for (guint i = 0; i < extra->len; i++)
        g_ptr_array_add(all, extra->pdata[i]);
    gboolean added = chroot_pacman(&error, "Download apps", options, all);
    if (!added && extra->len) {
        g_autofree char *names = joined(extra);
        g_autofree char *reason = install_pacman_reason(error->message);
        warn("Could not install %s: %s.", names, reason);
        g_clear_error(&error);
        added = chroot_pacman(&error, "Download apps", options, add);
    }
    if (!added) {
        g_autofree char *names = joined(all->len ? all : aur);
        g_autofree char *reason = install_pacman_reason(error ? error->message : NULL);
        warn("Could not download %s. Check the internet connection, then install them later. (%s)", names, reason);
        g_clear_error(&error);
        nvidia_added = FALSE;
        return;
    }
    for (guint i = 0; i < units->len; i++) {
        const char *enable[] = {"arch-chroot", "/mnt", "systemctl", "enable", units->pdata[i], NULL};
        if (!run_cmd(NULL, "enable", enable))
            warn("Could not turn on %s.", (char *)units->pdata[i]);
    }
    for (guint i = 0; i < posts->len; i++) {
        const char *sh[] = {"arch-chroot", "/mnt", "sh", "-c", posts->pdata[i], NULL};
        if (!run_cmd(NULL, "configure", sh))
            warn("Could not finish setting up an app: %s", (char *)posts->pdata[i]);
    }
    if (aur->len) {
        step(progress, user, "Building apps from the AUR", 0.8);
        install_aur(plan, aur);
    }
}

/* A trusted, read-only media marker and the target squashfs must agree with the live system.
 * Validate the entire plan before partitioning. Credentials travel only through a pipe. */
static gboolean apt_stage(const InstallPlan *plan, const char *stage, GError **error) {
    g_autoptr(GSubprocess) proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_PIPE, error, STILLO_LIBEXEC "/stillo-install-apt", stage, NULL);
    if (!proc)
        return FALSE;
    InstallPlan safe = *plan;
    safe.passphrase = NULL;
    g_autofree char *data = install_plan_serialize(&safe);
    g_autofree char *output = NULL, *err = NULL;
    gboolean ok = g_subprocess_communicate_utf8(proc, data, NULL, &output, &err, error);
    explicit_bzero(data, strlen(data));
    if (!ok)
        return FALSE;
    if (!g_subprocess_get_successful(proc))
        return fail(error, err && *err ? g_strstrip(err) : "The APT installation step failed.");
    if (output && *output)
        warn("%s", g_strstrip(output));
    return TRUE;
}

static gboolean install_steps(const InstallPlan *plan, void (*progress)(const char *, double, gpointer), gpointer user,
                              const char *esp, const char *root, const char **mapper, GError **error) {
    step(progress, user, "Preparing the disk", 0.03);
    const char *zap[] = {"sgdisk", "--zap-all", plan->disk, NULL};
    const char *efi[] = {"sgdisk", "-n", "1:0:+1G", "-t", "1:ef00", "-c", "1:EFI", plan->disk, NULL};
    const char *sys[] = {"sgdisk", "-n", "2:0:0", "-t", "2:8300", "-c", "2:Stillo", plan->disk, NULL};
    gboolean bios = !g_file_test("/sys/firmware/efi", G_FILE_TEST_IS_DIR);
    /* GRUB on a BIOS machine needs a small BIOS boot partition on a GPT disk. */
    const char *bios_part[] = {"sgdisk", "-n", "3:0:+1M", "-t", "3:ef02", "-c", "3:BIOS", plan->disk, NULL};
    const char *sys_bios[] = {"sgdisk", "-n", "2:0:-2M", "-t", "2:8300", "-c", "2:Stillo", plan->disk, NULL};
    const char *boot[] = {"sgdisk", "-n", "4:0:+2G", "-t", "4:8300", "-c", "4:Boot", plan->disk, NULL};
    if (!run_cmd(error, "Clear the disk", zap) || !run_cmd(error, "Create the EFI partition", efi) ||
        (install_uses_apt() && !run_cmd(error, "Create the boot partition", boot)) ||
        !run_cmd(error, "Create the Stillo partition", bios ? sys_bios : sys))
        return FALSE;
    if (bios && !run_cmd(error, "Create the BIOS boot partition", bios_part))
        return FALSE;
    const char *probe[] = {"partprobe", plan->disk, NULL};
    run_cmd(NULL, "reread partitions", probe);
    const char *settle[] = {"udevadm", "settle", NULL};
    run_cmd(NULL, "settle", settle);
    for (int i = 0; i < 50 && (!g_file_test(esp, G_FILE_TEST_EXISTS) || !g_file_test(root, G_FILE_TEST_EXISTS)); i++)
        g_usleep(100000);
    if (!g_file_test(root, G_FILE_TEST_EXISTS))
        return fail(error, "The new partitions did not appear.");

    if (plan->encrypt) {
        step(progress, user, "Encrypting the disk", 0.12);
        g_autofree char *dir = g_dir_make_tmp("stillo-luks-XXXXXX", error);
        if (!dir)
            return FALSE;
        g_autofree char *key = g_build_filename(dir, "key", NULL);
        gboolean ok = write_file(key, plan->passphrase, 0600, error);
        const char *luks[] = {"cryptsetup", "luksFormat", "--type", "luks2", "--batch-mode", "--key-file", key, root, NULL};
        const char *open[] = {"cryptsetup", "open", "--key-file", key, root, "stillo", NULL};
        ok = ok && run_cmd(error, "Encrypt the partition", luks) && run_cmd(error, "Open the encrypted partition", open);
        unlink(key);
        rmdir(dir);
        if (!ok)
            return FALSE;
        *mapper = "/dev/mapper/stillo";
    }

    step(progress, user, "Creating filesystems", 0.2);
    const char *fs = plan->filesystem ? plan->filesystem : "ext4";
    const char *mk_btrfs[] = {"mkfs.btrfs", "-f", "-L", "stillo", *mapper, NULL};
    const char *mk_xfs[] = {"mkfs.xfs", "-f", "-L", "stillo", *mapper, NULL};
    const char *mk_ext4[] = {"mkfs.ext4", "-F", "-L", "stillo", *mapper, NULL};
    const char *const *mk = g_str_equal(fs, "btrfs") ? mk_btrfs : g_str_equal(fs, "xfs") ? mk_xfs : mk_ext4;
    const char *fat[] = {"mkfs.fat", "-F", "32", "-n", "EFI", esp, NULL};
    if (!run_cmd(error, "Create the Stillo filesystem", mk) || !run_cmd(error, "Create the EFI filesystem", fat))
        return FALSE;
    g_mkdir_with_parents("/mnt", 0755);
    const char *mount_root[] = {"mount", *mapper, "/mnt", NULL};
    /* Only root reads the EFI partition: it holds the boot loader's random seed. genfstab keeps the masks. */
    const char *mount_esp[] = {"mount", "-o", "fmask=0077,dmask=0077", esp, "/mnt/boot", NULL};
    if (!run_cmd(error, "Mount Stillo", mount_root))
        return FALSE;
    g_mkdir_with_parents("/mnt/boot", 0755);
    if (install_uses_apt()) {
        step(progress, user, "Copying the live image", 0.30);
        if (!apt_stage(plan, "copy", error) || !make_swap(plan, error))
            return FALSE;
        step(progress, user, "Configuring accounts, packages and GRUB", 0.65);
        return apt_stage(plan, "configure", error);
    }
    if (!run_cmd(error, "Mount the EFI partition", mount_esp))
        return FALSE;

    step(progress, user, "Copying Stillo", 0.3);
    if (g_file_test("/run/archiso/airootfs/etc", G_FILE_TEST_IS_DIR)) {
        const char *rsync[] = {"rsync", "-aAXH", "--numeric-ids", "--exclude", "/dev/*", "--exclude", "/proc/*",
                               "--exclude", "/sys/*", "--exclude", "/run/*", "--exclude", "/tmp/*", "--exclude", "/mnt/*",
                               "--exclude", "/var/cache/pacman/pkg/*", "/run/archiso/airootfs/", "/mnt/", NULL};
        if (!run_cmd(error, "Copy the live system", rsync))
            return FALSE;
    } else if (g_file_test(ISO_BASE "/x86_64/airootfs.sfs", G_FILE_TEST_IS_REGULAR)) {
        const char *unsquash[] = {"unsquashfs", "-f", "-d", "/mnt", ISO_BASE "/x86_64/airootfs.sfs", NULL};
        if (!run_cmd(error, "Unpack the live system", unsquash))
            return FALSE;
    } else {
        return fail(error, "The live system image was not found.");
    }

    step(progress, user, "Setting up the system", 0.62);
    const char *gen[] = {"genfstab", "-U", "/mnt", NULL};
    g_autofree char *fstab = output_of(gen);
    if (!fstab)
        return fail(error, "Could not write the list of filesystems.");
    g_autofree char *fstab_nl = g_strconcat(fstab, "\n", NULL);
    if (!write_file("/mnt/etc/fstab", fstab_nl, 0644, error) || !make_swap(plan, error))
        return FALSE;
    remove_live_parts();
    if (!configure_system(plan, error))
        return FALSE;

    step(progress, user, "Creating the account", 0.72);
    if (!create_account(plan, error))
        return FALSE;

    choose_kernel(plan);
    install_apps(plan, progress, user);
    finish_kernel(plan);
    install_drivers(progress, user);

    step(progress, user, "Installing the boot loader", 0.88);
    if (!build_initramfs(plan, error) || !install_boot_loader(plan, root, *mapper, error))
        return FALSE;
    const char *enable[] = {"arch-chroot", "/mnt", "systemctl", "enable", "NetworkManager.service", NULL};
    run_cmd(NULL, "enable services", enable);
    step(progress, user, "Finishing", 0.97);
    const char *sync[] = {"sync", NULL};
    run_cmd(NULL, "sync", sync);
    return TRUE;
}

gboolean install_run(const InstallPlan *plan, void (*progress)(const char *, double, gpointer), gpointer user, GError **error) {
    if (!target_allowed(plan, error))
        return FALSE;
    if (install_uses_apt()) {
        if (!apt_stage(plan, "check", error))
            return FALSE;
    } else if (!g_str_equal(install_backend(), "pacman")) {
        return fail(error, "Cannot identify a supported installation system.");
    }
    g_autofree char *esp = part_path(plan->disk, 1);
    g_autofree char *root = part_path(plan->disk, 2);
    const char *mapper = root;
    cleanup_mounts(FALSE);
    gboolean ok = install_steps(plan, progress, user, esp, root, &mapper, error);
    cleanup_mounts(plan->encrypt);
    if (ok)
        step(progress, user, "Stillo is installed", 1);
    return ok;
}

/* ---- the root helper ------------------------------------------------------ */

static const char *const plan_keys[] = {"language", "timezone", "layout", "variant", "mode", "disk", "filesystem", "swap",
                                        "bootloader", "full_name", "username", "password", "hostname", "passphrase",
                                        "confirm", "add", "remove", "extra", "kernel", "updates", NULL};

static const char **plan_slot(InstallPlan *plan, int i) {
    const char **slots[] = {&plan->language, &plan->timezone, &plan->layout, &plan->variant, &plan->mode, &plan->disk,
                            &plan->filesystem, &plan->swap, &plan->bootloader, &plan->full_name, &plan->username,
                            &plan->password, &plan->hostname, &plan->passphrase, &plan->confirm, &plan->add,
                            &plan->remove, &plan->extra, &plan->kernel, &plan->updates};
    return slots[i];
}

char *install_plan_serialize(const InstallPlan *plan) {
    GKeyFile *file = g_key_file_new();
    for (int i = 0; plan_keys[i]; i++) {
        const char *value = *plan_slot((InstallPlan *)plan, i);
        g_key_file_set_string(file, "plan", plan_keys[i], value ? value : "");
    }
    g_key_file_set_boolean(file, "plan", "encrypt", plan->encrypt);
    g_key_file_set_boolean(file, "plan", "autologin", plan->autologin);
    g_key_file_set_boolean(file, "plan", "light", plan->light);
    char *text = g_key_file_to_data(file, NULL, NULL);
    g_key_file_free(file);
    return text;
}

static void print_progress(const char *text, double fraction, gpointer user) {
    (void)user;
    printf("PROGRESS %.3f %s\n", fraction, text);
    fflush(stdout);
}

int install_apply_main(void) {
    GString *input = g_string_new(NULL);
    char buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, stdin)) > 0 && input->len < 65536)
        g_string_append_len(input, buffer, (gssize)n);
    GKeyFile *file = g_key_file_new();
    InstallPlan plan = {0};
    GError *error = NULL;
    gboolean ok = g_key_file_load_from_data(file, input->str, input->len, G_KEY_FILE_NONE, &error);
    explicit_bzero(input->str, input->len);
    g_string_free(input, TRUE);
    char *values[G_N_ELEMENTS(plan_keys)] = {0};
    if (ok) {
        for (int i = 0; plan_keys[i]; i++) {
            values[i] = g_key_file_get_string(file, "plan", plan_keys[i], NULL);
            *plan_slot(&plan, i) = values[i];
        }
        plan.encrypt = g_key_file_get_boolean(file, "plan", "encrypt", NULL);
        plan.autologin = g_key_file_get_boolean(file, "plan", "autologin", NULL);
        plan.light = g_key_file_get_boolean(file, "plan", "light", NULL);
        ok = install_run(&plan, print_progress, NULL, &error);
    }
    if (ok) {
        const char *const *notes = install_warnings();
        for (int i = 0; notes[i]; i++)
            printf("WARN %s\n", notes[i]);
        printf("DONE\n");
    } else {
        char *flat = g_strdelimit(g_strdup(error ? error->message : "The installation stopped."), "\n", ' ');
        printf("ERROR %s\n", flat);
        g_free(flat);
    }
    fflush(stdout);
    for (guint i = 0; i < G_N_ELEMENTS(values); i++) {
        if (values[i])
            explicit_bzero(values[i], strlen(values[i]));
        g_free(values[i]);
    }
    g_key_file_free(file);
    g_clear_error(&error);
    return ok ? 0 : 1;
}
