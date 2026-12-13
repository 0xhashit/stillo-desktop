/* Dynamic wallpapers: GNOME time-based XML, the standard day stretched between sunrise and sunset, macOS
 * solar metadata, places from the time zone tables, and typed coordinates. */
#include "../src/shell/dynamic.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void fg_dynamic_apple_layout(const char *xmp, guint count, double *times, int *light, int *dark);

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static gboolean near(double a, double b, double tolerance) {
    return fabs(a - b) <= tolerance;
}

static const char *base(const char *path) {
    const char *slash = path ? strrchr(path, '/') : NULL;
    return slash ? slash + 1 : path;
}

static void test_xml(const char *dir) {
    /* Night until 06:00, then a one-hour dawn, day until 18:00, a one-hour dusk, night again. */
    const char *xml =
        "<background><starttime><year>2020</year><month>1</month><day>1</day><hour>6</hour><minute>0</minute>"
        "<second>0</second></starttime>"
        "<transition type=\"overlay\"><duration>3600</duration><from>night.jpg</from><to>day.jpg</to></transition>"
        "<static><duration>39600.0</duration><file>day.jpg</file></static>"
        "<transition><duration>3600</duration><from>day.jpg</from><to>/abs/night.jpg</to></transition>"
        "<static><duration>39600</duration><file><size width=\"1\" height=\"1\">/abs/night.jpg</size></file></static>"
        "</background>";
    g_autofree char *path = g_build_filename(dir, "set.xml", NULL);
    g_file_set_contents(path, xml, -1, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(FgDynamic) d = fg_dynamic_load(path, FALSE, &error);
    CHECK(d != NULL, "XML set loads: %s", error ? error->message : "");
    if (!d) return;
    CHECK(fg_dynamic_daily(d), "a 24-hour cycle follows the day");
    CHECK(fg_dynamic_files(d)->len == 3, "three distinct files, got %u", fg_dynamic_files(d)->len);
    FgDynamicFrame f;
    fg_dynamic_at(d, 6.5 * 3600, &f);
    CHECK(f.to && g_str_equal(base(f.from), "night.jpg") && g_str_equal(base(f.to), "day.jpg") && near(f.blend, 0.5, 1e-6),
          "06:30 is half way from night to day (%s %s %.2f)", f.from, f.to, f.blend);
    g_autofree char *relative = g_build_filename(dir, "day.jpg", NULL);
    CHECK(g_str_equal(f.to, relative), "relative paths resolve beside the XML: %s", f.to);
    fg_dynamic_at(d, 12 * 3600, &f);
    CHECK(!f.to && g_str_equal(base(f.from), "day.jpg"), "noon holds the day picture");
    fg_dynamic_at(d, 2 * 3600, &f);
    CHECK(!f.to && g_str_equal(f.from, "/abs/night.jpg"), "02:00 wraps around to the night picture: %s", f.from);
    CHECK(g_str_equal(base(fg_dynamic_appearance(d, FALSE)), "day.jpg"), "the light picture is noon's");
    CHECK(g_str_equal(fg_dynamic_appearance(d, TRUE), "/abs/night.jpg"), "the dark picture is midnight's");
    /* A second load is served from the cache. */
    g_autoptr(FgDynamic) again = fg_dynamic_load(path, FALSE, NULL);
    CHECK(again == d, "the loaded set is cached");

    g_autofree char *other = g_build_filename(dir, "fonts.xml", NULL);
    g_file_set_contents(other, "<fontconfig><dir>x</dir></fontconfig>", -1, NULL);
    g_clear_error(&error);
    g_autoptr(FgDynamic) none = fg_dynamic_load(other, FALSE, &error);
    CHECK(!none && error, "other XML is not a set");
}

static void test_sun(void) {
    /* Vienna, 9 December 2026: sunrise 07:35, sunset 16:00 (CET). */
    g_autoptr(GDateTime) day = g_date_time_new_local(2026, 12, 9, 12, 0, 0);
    double rise, noon, set;
    gboolean polar;
    gboolean ok = fg_sun_times(48.2083, 16.3731, day, &rise, &noon, &set, &polar);
    CHECK(ok, "the sun rises in Vienna");
    CHECK(near(rise, 7 * 3600 + 35 * 60, 300), "Vienna sunrise near 07:35, got %02d:%02d", (int)rise / 3600, (int)rise % 3600 / 60);
    CHECK(near(set, 16 * 3600 + 0 * 60, 300), "Vienna sunset near 16:00, got %02d:%02d", (int)set / 3600, (int)set % 3600 / 60);
    CHECK(near(noon, 11 * 3600 + 47 * 60, 300), "Vienna solar noon near 11:47, got %02d:%02d", (int)noon / 3600, (int)noon % 3600 / 60);
    /* Real sunrise maps onto the standard 06:00, real sunset onto 18:00. */
    int rh = (int)rise / 3600, rm = (int)rise % 3600 / 60, sh = (int)set / 3600, sm = (int)set % 3600 / 60;
    g_autoptr(GDateTime) at_rise = g_date_time_new_local(2026, 12, 9, rh, rm, 0);
    g_autoptr(GDateTime) at_set = g_date_time_new_local(2026, 12, 9, sh, sm, 0);
    double t1 = fg_dynamic_standard_time(at_rise, FG_DYNAMIC_SUN, TRUE, 48.2083, 16.3731);
    double t2 = fg_dynamic_standard_time(at_set, FG_DYNAMIC_SUN, TRUE, 48.2083, 16.3731);
    CHECK(near(t1, 6 * 3600, 200), "sunrise is standard 06:00, got %.0f", t1);
    CHECK(near(t2, 18 * 3600, 200), "sunset is standard 18:00, got %.0f", t2);
    double clock = fg_dynamic_standard_time(at_rise, FG_DYNAMIC_CLOCK, TRUE, 48.2083, 16.3731);
    CHECK(near(clock, rh * 3600 + rm * 60, 1), "the clock timing is the clock");
    /* Monotonic through the day. */
    double last = -1;
    gboolean increasing = TRUE;
    for (int m = 0; m < 24 * 60; m += 10) {
        g_autoptr(GDateTime) t = g_date_time_new_local(2026, 12, 9, m / 60, m % 60, 0);
        double s = fg_dynamic_standard_time(t, FG_DYNAMIC_SUN, TRUE, 48.2083, 16.3731);
        /* It wraps once, at solar midnight. */
        if (last >= 0 && s < last && !(last > 20 * 3600 && s < 4 * 3600)) increasing = FALSE;
        last = s;
    }
    CHECK(increasing, "the standard day only moves forward");
    /* Tromsø in December: polar night, but still a time. */
    g_autoptr(GDateTime) winter = g_date_time_new_local(2026, 12, 20, 12, 0, 0);
    ok = fg_sun_times(69.65, 18.96, winter, &rise, &noon, &set, &polar);
    CHECK(!ok && !polar, "polar night in Tromsø");
    double t = fg_dynamic_standard_time(winter, FG_DYNAMIC_SUN, TRUE, 69.65, 18.96);
    CHECK(t >= 18 * 3600 || t < 6 * 3600, "the polar night stays night, got %.0f", t);
}

static void test_apple(void) {
    static const guint8 plist[] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x30,0x30,0xd2,0x01,0x02,0x03,0x08,0x52,0x61,0x70,0x52,0x73,0x69,0xd2,0x04,0x05,
        0x06,0x07,0x51,0x64,0x51,0x6c,0x10,0x00,0x10,0x01,0xa3,0x09,0x0e,0x11,0xd3,0x0a,0x0b,0x0c,0x0d,0x06,0x06,0x51,
        0x61,0x51,0x69,0x51,0x7a,0x13,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xe2,0xd3,0x0a,0x0b,0x0c,0x0f,0x07,0x10,0x23,
        0x40,0x44,0x40,0x00,0x00,0x00,0x00,0x00,0x10,0xaa,0xd3,0x0a,0x0b,0x0c,0x12,0x13,0x14,0x10,0x0a,0x10,0x02,0x10,
        0xfa,0x08,0x0d,0x10,0x13,0x18,0x1a,0x1c,0x1e,0x20,0x24,0x2b,0x2d,0x2f,0x31,0x3a,0x41,0x4a,0x4c,0x53,0x55,0x57,
        0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x15,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x59};
    g_autofree char *b64 = g_base64_encode(plist, sizeof plist);
    g_autofree char *xmp = g_strdup_printf("<x:xmpmeta><rdf:Description apple_desktop:solar=\"%s\"/></x:xmpmeta>", b64);
    double times[3];
    int light, dark;
    fg_dynamic_apple_layout(xmp, 3, times, &light, &dark);
    CHECK(light == 1 && dark == 0, "light and dark pictures from ap (got %d %d)", light, dark);
    /* -30 degrees due north is deep night (the standard sun sinks to -45 at midnight); 40.5 degrees just before south is about noon (the
     * standard sun peaks at 45); 10 degrees in the west is late afternoon. */
    CHECK(times[0] >= 0 && times[0] < 5 * 3600, "a sun 30 degrees under the northern horizon is before dawn: %.0f", times[0]);
    CHECK(near(times[1], 11 * 3600, 3600), "high morning sun before noon: %.0f", times[1]);
    CHECK(times[2] > 15 * 3600 && times[2] < 18 * 3600, "low western sun in the late afternoon: %.0f", times[2]);
    g_autofree char *element = g_strdup_printf("<apple_desktop:solar>%s</apple_desktop:solar>", b64);
    fg_dynamic_apple_layout(element, 3, times, &light, &dark);
    CHECK(light == 1, "metadata written as an element reads the same");
    fg_dynamic_apple_layout("<x:xmpmeta/>", 3, times, &light, &dark);
    CHECK(light < 0 && times[0] < 0, "no metadata, no times");
}

static void test_places(void) {
    double lat, lon;
    CHECK(fg_parse_coordinates("48.21, 16.37", &lat, &lon) && near(lat, 48.21, 1e-9) && near(lon, 16.37, 1e-9), "decimal pair");
    CHECK(fg_parse_coordinates("33.9S 18.4E", &lat, &lon) && near(lat, -33.9, 1e-9) && near(lon, 18.4, 1e-9), "hemisphere letters");
    CHECK(fg_parse_coordinates("40.7° N, 74.0° W", &lat, &lon) && near(lon, -74.0, 1e-9), "degree signs");
    CHECK(!fg_parse_coordinates("Vienna", &lat, &lon), "a name is not coordinates");
    CHECK(!fg_parse_coordinates("95, 10", &lat, &lon), "latitude past the pole");
    const GPtrArray *places = fg_places();
    CHECK(places->len > 200, "time zone places are listed (%u)", places->len);
    g_setenv("TZ", "Europe/Vienna", TRUE);
    const FgPlace *p = fg_place_of_time_zone();
    CHECK(p && g_str_equal(p->name, "Vienna") && near(p->latitude, 48.2167, 0.01) && near(p->longitude, 16.3333, 0.01),
          "the place of Europe/Vienna");
    g_setenv("TZ", "America/Argentina/Buenos_Aires", TRUE);
    p = fg_place_of_time_zone();
    CHECK(p && g_str_equal(p->name, "Buenos Aires") && p->latitude < 0 && p->longitude < 0, "southern and western coordinates");
    g_setenv("TZ", "UTC", TRUE);
    CHECK(fg_place_of_time_zone() == NULL, "UTC names no place");
    g_setenv("TZ", "Europe/Vienna", TRUE);
}

int main(void) {
    g_setenv("TZ", "Europe/Vienna", TRUE);
    tzset();
    g_autofree char *dir = g_dir_make_tmp("stillo-dynamic-XXXXXX", NULL);
    g_setenv("XDG_CACHE_HOME", dir, TRUE);
    test_xml(dir);
    test_sun();
    test_apple();
    test_places();
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else printf("dynamic wallpapers: all checks passed\n");
    return failures ? 1 : 0;
}
