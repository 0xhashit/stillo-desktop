#pragma once
#include <glib.h>

typedef struct {
    char *name, *fs, *label;
    guint64 size;
} Partition;

typedef struct {
    char *name;  /* nvme0n1 */
    char *path;  /* /dev/nvme0n1 */
    char *model; /* Samsung SSD 980 */
    char *transport; /* nvme, usb, sata, virtio */
    guint64 size;
    gboolean removable;
    gboolean protected_disk; /* holds the installation media or the running system */
    Partition parts[16];
    int nparts;
} Disk;

/* Smallest disk the installer offers: the system takes about 5 GB, the EFI partition 1 GB, and updates need room.
 * Below DISK_GOOD_BYTES the page says that little is left for apps. */
#define DISK_MIN_BYTES (10ull << 30)
#define DISK_GOOD_BYTES (20ull << 30)

/* The disks of this computer, or two example disks in a preview. The array owns its Disks. */
GPtrArray *disks_list(gboolean preview);
const char *disk_icon(const Disk *disk);
