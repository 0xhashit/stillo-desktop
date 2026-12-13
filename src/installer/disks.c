/* The disks the installer can offer, read with lsblk. Nothing here writes. */
#include "disks.h"
#include "install.h"

#include <string.h>

static void disk_free(gpointer data) {
    Disk *disk = data;
    g_free(disk->name);
    g_free(disk->path);
    g_free(disk->model);
    g_free(disk->transport);
    for (int i = 0; i < disk->nparts; i++) {
        g_free(disk->parts[i].name);
        g_free(disk->parts[i].fs);
        g_free(disk->parts[i].label);
    }
    g_free(disk);
}

static Disk *demo(const char *name, const char *model, const char *transport, guint64 size, gboolean protected_disk) {
    Disk *disk = g_new0(Disk, 1);
    disk->name = g_strdup(name);
    disk->path = g_strdup_printf("/dev/%s", name);
    disk->model = g_strdup(model);
    disk->transport = g_strdup(transport);
    disk->size = size;
    disk->protected_disk = protected_disk;
    disk->removable = g_str_equal(transport, "usb");
    return disk;
}

static void demo_part(Disk *disk, const char *name, const char *fs, const char *label, guint64 size) {
    Partition *part = &disk->parts[disk->nparts++];
    part->name = g_strdup(name);
    part->fs = g_strdup(fs);
    part->label = g_strdup(label);
    part->size = size;
}

/* lsblk -P prints KEY="value" pairs, with odd bytes as \xNN. */
static char *unescape(const char *text) {
    GString *out = g_string_new(NULL);
    for (const char *p = text; *p; p++) {
        if (p[0] == '\\' && p[1] == 'x' && g_ascii_isxdigit(p[2]) && g_ascii_isxdigit(p[3])) {
            g_string_append_c(out, (char)(g_ascii_xdigit_value(p[2]) * 16 + g_ascii_xdigit_value(p[3])));
            p += 3;
        } else {
            g_string_append_c(out, *p);
        }
    }
    return g_strstrip(g_string_free(out, FALSE));
}

static GHashTable *parse_line(const char *line) {
    GHashTable *fields = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GRegex *pair = g_regex_new("([A-Z:-]+)=\"([^\"]*)\"", 0, 0, NULL);
    GMatchInfo *match = NULL;
    g_regex_match(pair, line, 0, &match);
    while (g_match_info_matches(match)) {
        char *key = g_match_info_fetch(match, 1);
        char *raw = g_match_info_fetch(match, 2);
        g_hash_table_replace(fields, key, unescape(raw));
        g_free(raw);
        g_match_info_next(match, NULL);
    }
    g_match_info_free(match);
    g_regex_unref(pair);
    return fields;
}

GPtrArray *disks_list(gboolean preview) {
    GPtrArray *disks = g_ptr_array_new_with_free_func(disk_free);
    if (preview) {
        Disk *ssd = demo("nvme0n1", "Samsung SSD 980", "nvme", 512ull << 30, FALSE);
        demo_part(ssd, "nvme0n1p1", "vfat", "EFI", 512ull << 20);
        demo_part(ssd, "nvme0n1p2", "ntfs", "Windows", 300ull << 30);
        demo_part(ssd, "nvme0n1p3", "ext4", "Linux", 180ull << 30);
        g_ptr_array_add(disks, ssd);
        Disk *hdd = demo("sda", "WDC WD20EZAZ", "sata", 2000ull * 1000 * 1000 * 1000, FALSE);
        demo_part(hdd, "sda1", "ext4", "Backup", 2000ull * 1000 * 1000 * 1000);
        g_ptr_array_add(disks, hdd);
        Disk *usb = demo("sdb", "Stillo installer", "usb", 16ull << 30, TRUE);
        demo_part(usb, "sdb1", "iso9660", "STILLO", 1ull << 30);
        g_ptr_array_add(disks, usb);
        return disks;
    }
    const char *argv[] = {"lsblk", "-P", "-b", "-o", "NAME,PATH,TYPE,SIZE,MODEL,TRAN,RM,RO,FSTYPE,LABEL,PKNAME", NULL};
    char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL,
                      &status, NULL) ||
        !g_spawn_check_wait_status(status, NULL)) {
        g_free(out);
        return disks;
    }
    g_autofree char *protected_path = install_protected_disk();
    const char *test_target = g_getenv("STILLO_INSTALL_TARGET");
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    g_free(out);
    for (int i = 0; lines[i]; i++) {
        if (!*lines[i])
            continue;
        GHashTable *f = parse_line(lines[i]);
        const char *type = g_hash_table_lookup(f, "TYPE");
        const char *path = g_hash_table_lookup(f, "PATH");
        const char *name = g_hash_table_lookup(f, "NAME");
        gboolean test_loop = type && g_str_equal(type, "loop") && g_strcmp0(path, test_target) == 0;
        if (type && (g_str_equal(type, "disk") || test_loop) && g_strcmp0(g_hash_table_lookup(f, "RO"), "1") != 0 &&
            name && !g_str_has_prefix(name, "zram")) {
            Disk *disk = g_new0(Disk, 1);
            disk->name = g_strdup(name);
            disk->path = g_strdup(path);
            const char *model = g_hash_table_lookup(f, "MODEL");
            disk->model = g_strdup(model && *model ? model : test_loop ? "Test image" : "Disk");
            disk->transport = g_strdup(g_hash_table_lookup(f, "TRAN"));
            disk->size = g_ascii_strtoull(g_hash_table_lookup(f, "SIZE"), NULL, 10);
            disk->removable = g_strcmp0(g_hash_table_lookup(f, "RM"), "1") == 0;
            disk->protected_disk = protected_path && g_strcmp0(protected_path, path) == 0;
            g_ptr_array_add(disks, disk);
        } else if (type && g_str_equal(type, "part")) {
            const char *parent = g_hash_table_lookup(f, "PKNAME");
            for (guint d = 0; d < disks->len; d++) {
                Disk *disk = disks->pdata[d];
                if (g_strcmp0(disk->name, parent) != 0 || disk->nparts >= (int)G_N_ELEMENTS(disk->parts))
                    continue;
                Partition *part = &disk->parts[disk->nparts++];
                part->name = g_strdup(name);
                part->fs = g_strdup(g_hash_table_lookup(f, "FSTYPE"));
                part->label = g_strdup(g_hash_table_lookup(f, "LABEL"));
                part->size = g_ascii_strtoull(g_hash_table_lookup(f, "SIZE"), NULL, 10);
            }
        }
        g_hash_table_unref(f);
    }
    return disks;
}

const char *disk_icon(const Disk *disk) {
    if (disk->removable || g_strcmp0(disk->transport, "usb") == 0)
        return "drive-removable-media-symbolic";
    return "drive-harddisk-symbolic";
}
