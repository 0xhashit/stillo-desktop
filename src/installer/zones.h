#pragma once
#include <glib.h>

/* One IANA time zone the installer is willing to offer. Zones whose country
 * code in zone1970.tab includes RU are never loaded, so they cannot be
 * chosen and the map has no coordinate for them. */
typedef struct {
    char *area; /* "Europe" */
    char *city; /* "Stockholm" */
    char *name; /* "Europe/Stockholm" */
    double lat, lon;
} Zone;

void zones_load(void);
const Zone *zone_default(void);
const Zone *zone_find(const char *name);
/* Areas in display order. Owned by zones_load. */
char **zone_areas(guint *length);
/* Zones in one area, sorted by city. Pointers are into the loaded table. */
const Zone **zones_in_area(const char *area, guint *length);
/* 0 when Moscow, Simferopol and Vladivostok are absent and Stockholm and Kyiv are present. */
int zones_self_check(void);
