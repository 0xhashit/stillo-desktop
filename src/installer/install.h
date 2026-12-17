#pragma once
#include <glib.h>

typedef struct {
    const char *language, *timezone, *layout, *variant;
    const char *mode; /* erase (the only mode this version writes) */
    const char *disk; /* /dev/nvme0n1 */
    const char *filesystem; /* ext4, btrfs, xfs */
    const char *swap; /* none, file, hibernate */
    const char *bootloader; /* systemd-boot, grub */
    const char *full_name, *username, *password, *hostname, *passphrase;
    gboolean encrypt, autologin, light;
    const char *confirm; /* disk basename, required for erase */
    /* Apps (ids from apps.c) to add or leave out, space-separated, and more packages by name. */
    const char *add, *remove, *extra;
    const char *kernel;  /* lts (the default) or mainline */
    const char *updates; /* automatic updates: off, security (the default) or all */
} InstallPlan;

gboolean install_is_live(void);
gboolean install_uses_apt(void);
/* Sentences describing the write. No secrets. */
char **install_describe(const InstallPlan *plan);

/* Field checks shared by the window and the root helper. Each returns NULL when the value is fine, or a short
 * sentence saying what to change. */
const char *install_check_username(const char *name);
const char *install_check_hostname(const char *name);
const char *install_check_full_name(const char *name);
const char *install_check_password(const char *password, const char *again);
/* The text-console keymap (vconsole.conf KEYMAP) for an XKB layout and variant, looked up under ROOT. */
char *install_console_keymap(const char *root, const char *layout, const char *variant);

/* The disk that holds the running system or the installation media, as /dev/sdX, or NULL. */
char *install_protected_disk(void);

gboolean install_run(const InstallPlan *plan, void (*progress)(const char *text, double fraction, gpointer user),
                     gpointer user, GError **error);

/* The window runs as the live user; the write runs as root in a second copy of the program, started with
 * sudo. The plan travels on that copy's stdin as a key file, and progress comes back on its stdout as lines:
 * "PROGRESS <fraction> <text>", then "DONE" or "ERROR <message>". */
char *install_plan_serialize(const InstallPlan *plan);
/* Things that went wrong without stopping the installation, such as an app that could not be downloaded. The
 * helper reports each as a line "WARN <text>" before DONE. */
const char *const *install_warnings(void);
/* A short, single-line explanation for a package manager warning. */
char *install_pacman_reason(const char *message);
int install_apply_main(void);
