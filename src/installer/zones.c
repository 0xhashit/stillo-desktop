#define _GNU_SOURCE /* realpath */
#include "zones.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Zone *zones;
static guint zone_count;
static char **areas;
static guint area_count;

/* zone1970.tab writes ISO 6709 positions as +DDMM+DDDMM or +DDMMSS+DDDMMSS. */
static gboolean decode_part(const char *digits, int length, int deg_digits, double *out) {
    if (length != deg_digits + 2 && length != deg_digits + 4)
        return FALSE;
    char buf[8] = {0};
    memcpy(buf, digits, (size_t)deg_digits);
    int deg = atoi(buf);
    memcpy(buf, digits + deg_digits, 2);
    buf[2] = 0;
    int min = atoi(buf);
    int sec = 0;
    if (length == deg_digits + 4) {
        memcpy(buf, digits + deg_digits + 2, 2);
        buf[2] = 0;
        sec = atoi(buf);
    }
    *out = deg + min / 60.0 + sec / 3600.0;
    return TRUE;
}

static gboolean parse_coord(const char *text, double *lat, double *lon) {
    if (text[0] != '+' && text[0] != '-')
        return FALSE;
    const char *sep = strpbrk(text + 1, "+-");
    if (!sep)
        return FALSE;
    int lat_len = (int)(sep - (text + 1));
    int lon_len = (int)strlen(sep + 1);
    double lat_abs = 0, lon_abs = 0;
    if (!decode_part(text + 1, lat_len, 2, &lat_abs) || !decode_part(sep + 1, lon_len, 3, &lon_abs))
        return FALSE;
    *lat = text[0] == '-' ? -lat_abs : lat_abs;
    *lon = sep[0] == '-' ? -lon_abs : lon_abs;
    return TRUE;
}

/* "RU" and "RU,UA" are Russia. "UA" alone is not. */
static gboolean country_is_russia(const char *codes) {
    for (const char *p = codes; *p;) {
        if (p[0] == 'R' && p[1] == 'U' && (p[2] == '\0' || p[2] == ','))
            return TRUE;
        const char *comma = strchr(p, ',');
        if (!comma)
            return FALSE;
        p = comma + 1;
    }
    return FALSE;
}

static int zone_by_city(const void *a, const void *b) {
    const Zone *za = *(const Zone *const *)a;
    const Zone *zb = *(const Zone *const *)b;
    return g_utf8_collate(za->city, zb->city);
}

static int area_by_name(const void *a, const void *b) {
    return g_utf8_collate(*(const char *const *)a, *(const char *const *)b);
}

/* zone1970.tab names every zone Russia claims, including Crimea (RU,UA).
 * zone.tab is the city list: it still has Europe/Stockholm, which zone1970
 * folds into Europe/Berlin. */
static GHashTable *russian_zones(void) {
    GHashTable *banned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    FILE *file = fopen("/usr/share/zoneinfo/zone1970.tab", "r");
    if (!file)
        return banned;
    char line[512];
    while (fgets(line, sizeof line, file)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        g_strchomp(line);
        char **fields = g_strsplit(line, "\t", 4);
        if (g_strv_length(fields) >= 3 && country_is_russia(fields[0]))
            g_hash_table_add(banned, g_strdup(fields[2]));
        g_strfreev(fields);
    }
    fclose(file);
    return banned;
}

static gboolean points_at_russia(const char *name, GHashTable *banned) {
    if (g_hash_table_contains(banned, name))
        return TRUE;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "/usr/share/zoneinfo/%s", name);
    char real[PATH_MAX];
    if (!realpath(path, real))
        return FALSE;
    const char *mark = strstr(real, "/zoneinfo/");
    return mark && g_hash_table_contains(banned, mark + strlen("/zoneinfo/"));
}

void zones_load(void) {
    if (zones)
        return;
    GPtrArray *loaded = g_ptr_array_new();
    GHashTable *seen_areas = g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *banned = russian_zones();
    FILE *file = fopen("/usr/share/zoneinfo/zone.tab", "r");
    if (!file) {
        Zone *fallback = g_new0(Zone, 1);
        fallback->area = g_strdup("Europe");
        fallback->city = g_strdup("Stockholm");
        fallback->name = g_strdup("Europe/Stockholm");
        fallback->lat = 59.333;
        fallback->lon = 18.05;
        g_ptr_array_add(loaded, fallback);
    } else {
        char line[512];
        while (fgets(line, sizeof line, file)) {
            if (line[0] == '#' || line[0] == '\n')
                continue;
            g_strchomp(line);
            char **fields = g_strsplit(line, "\t", 4);
            if (g_strv_length(fields) < 3 || country_is_russia(fields[0]) || points_at_russia(fields[2], banned)) {
                g_strfreev(fields);
                continue;
            }
            double lat = 0, lon = 0;
            if (!parse_coord(fields[1], &lat, &lon)) {
                g_strfreev(fields);
                continue;
            }
            const char *slash = strchr(fields[2], '/');
            if (!slash || slash == fields[2] || !slash[1]) {
                g_strfreev(fields);
                continue;
            }
            Zone *zone = g_new0(Zone, 1);
            zone->name = g_strdup(fields[2]);
            zone->area = g_strndup(fields[2], (gsize)(slash - fields[2]));
            zone->city = g_strdup(slash + 1);
            for (char *p = zone->city; *p; p++)
                if (*p == '_')
                    *p = ' ';
            zone->lat = lat;
            zone->lon = lon;
            g_ptr_array_add(loaded, zone);
            if (!g_hash_table_contains(seen_areas, zone->area))
                g_hash_table_add(seen_areas, zone->area);
            g_strfreev(fields);
        }
        fclose(file);
    }
    g_hash_table_destroy(banned);
    zone_count = loaded->len;
    zones = (Zone *)g_new(Zone, zone_count);
    for (guint i = 0; i < zone_count; i++) {
        Zone *zone = g_ptr_array_index(loaded, i);
        zones[i] = *zone;
        g_free(zone);
    }
    g_ptr_array_free(loaded, FALSE);
    area_count = g_hash_table_size(seen_areas);
    areas = g_new(char *, area_count);
    GHashTableIter iter;
    gpointer key;
    guint n = 0;
    g_hash_table_iter_init(&iter, seen_areas);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        areas[n++] = key;
    qsort(areas, area_count, sizeof *areas, area_by_name);
    g_hash_table_destroy(seen_areas);
}

const Zone *zone_find(const char *name) {
    zones_load();
    for (guint i = 0; i < zone_count; i++)
        if (g_strcmp0(zones[i].name, name) == 0)
            return &zones[i];
    return NULL;
}

const Zone *zone_default(void) {
    zones_load();
    char real[PATH_MAX];
    const Zone *found = NULL;
    if (realpath("/etc/localtime", real)) {
        const char *mark = strstr(real, "/zoneinfo/");
        if (mark)
            found = zone_find(mark + strlen("/zoneinfo/"));
    }
    if (!found)
        found = zone_find("Europe/Stockholm");
    if (!found && zone_count)
        found = &zones[0];
    return found;
}

char **zone_areas(guint *length) {
    zones_load();
    if (length)
        *length = area_count;
    return areas;
}

const Zone **zones_in_area(const char *area, guint *length) {
    zones_load();
    GPtrArray *matched = g_ptr_array_new();
    for (guint i = 0; i < zone_count; i++)
        if (g_strcmp0(zones[i].area, area) == 0)
            g_ptr_array_add(matched, &zones[i]);
    g_ptr_array_sort(matched, zone_by_city);
    if (length)
        *length = matched->len;
    const Zone **out = (const Zone **)g_ptr_array_free(matched, FALSE);
    return out;
}

int zones_self_check(void) {
    zones_load();
    const char *banned[] = {"Europe/Moscow", "Europe/Kaliningrad", "Europe/Simferopol", "Asia/Yekaterinburg",
                             "Asia/Vladivostok", "Asia/Kamchatka", NULL};
    for (int i = 0; banned[i]; i++) {
        if (zone_find(banned[i])) {
            fprintf(stderr, "zone still offered: %s\n", banned[i]);
            return 1;
        }
    }
    if (!zone_find("Europe/Stockholm") || !zone_find("Europe/Kyiv") || !zone_find("Asia/Tokyo")) {
        fprintf(stderr, "a zone outside Russia is missing\n");
        return 1;
    }
    guint n = 0;
    const Zone **europe = zones_in_area("Europe", &n);
    for (guint i = 0; i < n; i++) {
        if (g_str_has_prefix(europe[i]->name, "Europe/Moscow") || strstr(europe[i]->city, "Moscow")) {
            fprintf(stderr, "European city list contains %s\n", europe[i]->name);
            g_free(europe);
            return 1;
        }
    }
    g_free(europe);
    return 0;
}
