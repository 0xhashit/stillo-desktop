#pragma once
#include <glib.h>

/* The apps the installer offers. Items marked on_image are part of the live image and are installed unless the
 * person leaves them out; the others are downloaded from the Arch Linux repositories while installing, and their aur
 * names are built from the AUR with yay. The window shows this catalog and the root helper checks every name it gets
 * against it. */

typedef struct {
    const char *id;          /* the first package, used as the key in the plan */
    const char *title, *detail, *icon;
    const char *packages;    /* space-separated pacman names */
    const char *units;       /* space-separated systemd units to enable, or NULL */
    const char *post;        /* a shell line run in the new system after installing, or NULL */
    int download_mb;         /* rough download size, for the page footer */
    gboolean on_image;
    gboolean nvidia_only;    /* offered only when an NVIDIA graphics card is present */
    const char *aur;         /* space-separated AUR names, built after the packages, or NULL */
} AppItem;

typedef struct {
    const char *title, *detail;
    const AppItem *items;
    int n_items;
} AppGroup;

const AppGroup *apps_groups(int *count);
const AppItem *apps_find(const char *id);

/* True for a name pacman could accept as a package: lower-case letters, digits and @._+- only. */
gboolean apps_valid_package_name(const char *name);

/* True when the computer has an NVIDIA graphics card. */
gboolean apps_have_nvidia(void);
