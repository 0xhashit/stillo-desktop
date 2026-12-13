/* Dynamic wallpapers: sets of pictures that shift through the day or follow the light and dark appearance.
 * Shared by the shell, which paints them, and Stillo Settings, which previews them.
 *
 * Three kinds of file are read:
 *  - GNOME time-based XML (<background> with <starttime>, <static> and <transition>), which Stillo's own sets use.
 *  - macOS .heic dynamic wallpapers (apple_desktop:solar, :h24 or :apr metadata). Their frames are decoded once
 *    into ~/.cache/stillo/dynamic/ and read from there afterwards.
 *  - Nothing else: a still picture is not dynamic.
 *
 * Every set is laid out on a "standard day" whose sun rises at 06:00, culminates at 12:00 and sets at 18:00.
 * With the sun as the timing, today's real sunrise, noon and sunset for the chosen place are stretched onto
 * those hours, so a set drawn for a 12-hour day shows dawn at the real dawn in December and in June. */
#ifndef STILLO_DYNAMIC_H
#define STILLO_DYNAMIC_H

#include <gio/gio.h>

typedef struct FgDynamic FgDynamic;

/* What a set shows at one moment: from, or a blend towards to (blend 0..1). to is NULL when nothing blends. */
typedef struct {
    const char *from, *to;
    double blend;
} FgDynamicFrame;

typedef enum { FG_DYNAMIC_TIME, FG_DYNAMIC_APPEARANCE } FgDynamicMode;
typedef enum { FG_DYNAMIC_SUN, FG_DYNAMIC_CLOCK } FgDynamicTiming;

/* Whether a file could be a dynamic set (by name; fg_dynamic_load decides). */
gboolean fg_dynamic_candidate(const char *path);
/* Whether a set's frames still have to be decoded (a .heic seen for the first time). That takes seconds, so
 * do it with fg_dynamic_load_async. */
gboolean fg_dynamic_needs_decoding(const char *path);
/* A set, or NULL with error when the file is not one. With decode FALSE a .heic that is not decoded yet fails
 * with G_IO_ERROR_PENDING. Loaded sets are kept, so asking again is cheap. */
FgDynamic *fg_dynamic_load(const char *path, gboolean decode, GError **error);
void fg_dynamic_load_async(const char *path, GCancellable *cancel, GAsyncReadyCallback done, gpointer data);
FgDynamic *fg_dynamic_load_finish(GAsyncResult *result, GError **error);
FgDynamic *fg_dynamic_ref(FgDynamic *d);
void fg_dynamic_unref(FgDynamic *d);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FgDynamic, fg_dynamic_unref)

/* Every picture file the set shows, so that a picture list can leave its frames out. */
const GPtrArray *fg_dynamic_files(FgDynamic *d);
/* Whether the set follows the time of day (FALSE for a slideshow whose cycle is not a day). */
gboolean fg_dynamic_daily(FgDynamic *d);
/* The frame at a time on the standard day (seconds since midnight, 0..86400). A slideshow uses the clock. */
void fg_dynamic_at(FgDynamic *d, double day_seconds, FgDynamicFrame *frame);
/* The picture for the light or dark appearance: the set's own choice, else its noon and midnight frames. */
const char *fg_dynamic_appearance(FgDynamic *d, gboolean dark);

/* ---- Time of day ---- */

/* Today's sunrise, solar noon and sunset at a place, as local seconds since midnight. Returns FALSE when the
 * sun neither rises nor sets that day; *polar_day then says whether it stays up. */
gboolean fg_sun_times(double latitude, double longitude, GDateTime *day, double *rise, double *noon, double *set,
                      gboolean *polar_day);
/* The standard-day time for a local time: the clock itself, or stretched between sunrise and sunset. */
double fg_dynamic_standard_time(GDateTime *now, FgDynamicTiming timing, gboolean has_place, double latitude,
                                double longitude);

/* Places that time zones are named after (/usr/share/zoneinfo/zone1970.tab), for a location without network
 * lookups. */
typedef struct {
    char *name, *zone;
    double latitude, longitude;
} FgPlace;
const GPtrArray *fg_places(void);
/* The place of the session's time zone, or NULL (UTC, or a zone that names no city). */
const FgPlace *fg_place_of_time_zone(void);
/* "48.21, 16.37" or "48.21N 16.37E" as coordinates. */
gboolean fg_parse_coordinates(const char *text, double *latitude, double *longitude);

/* ---- Preferences in org.stillo.desktop.background ---- */

typedef struct {
    FgDynamicMode mode;
    FgDynamicTiming timing;
    gboolean has_place;
    double latitude, longitude;
    char *place; /* what to call it, such as "Vienna" */
    gboolean automatic; /* the place comes from the time zone */
} FgDynamicPrefs;
void fg_dynamic_prefs_read(GSettings *background, FgDynamicPrefs *prefs);
void fg_dynamic_prefs_clear(FgDynamicPrefs *prefs);
/* The frame a set shows now (or at the standard-day time at, when at >= 0) in an appearance. For checks,
 * STILLO_WALLPAPER_CLOCK=HH:MM in the environment stands in for the local time of day. */
void fg_dynamic_frame_now(FgDynamic *d, const FgDynamicPrefs *prefs, gboolean dark, double at, FgDynamicFrame *frame);

#endif
