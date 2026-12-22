#include "hot-corners.h"

#include <gio/gio.h>

const char *const fg_corner_keys[FG_CORNER_COUNT] = {"hot-corner-top-left", "hot-corner-top-right",
                                                     "hot-corner-bottom-left", "hot-corner-bottom-right"};

static bool holds(const FgRect *outputs, int count, int x, int y) {
    for (int i = 0; i < count; ++i)
        if (x >= outputs[i].x && x < outputs[i].x + outputs[i].width && y >= outputs[i].y &&
            y < outputs[i].y + outputs[i].height) return true;
    return false;
}

static void corner_pixel(FgRect o, FgCorner corner, int *x, int *y) {
    bool right = corner == FG_CORNER_TOP_RIGHT || corner == FG_CORNER_BOTTOM_RIGHT;
    bool bottom = corner == FG_CORNER_BOTTOM_LEFT || corner == FG_CORNER_BOTTOM_RIGHT;
    *x = right ? o.x + o.width - 1 : o.x;
    *y = bottom ? o.y + o.height - 1 : o.y;
}

bool fg_corner_active(FgRect o, FgCorner corner, const FgRect *outputs, int count) {
    int x, y;
    corner_pixel(o, corner, &x, &y);
    return !holds(outputs, count, x == o.x ? x - 1 : x + 1, y) && !holds(outputs, count, x, y == o.y ? y - 1 : y + 1);
}

static double distance(FgRect o, FgCorner corner, double px, double py) {
    int x, y;
    corner_pixel(o, corner, &x, &y);
    /* The pointer is a point inside a pixel: measure from the pixel's edges. */
    double dx = px < x ? x - px : px > x + 1 ? px - x - 1 : 0, dy = py < y ? y - py : py > y + 1 ? py - y - 1 : 0;
    return MAX(dx, dy);
}

FgCorner fg_corner_at(const FgRect *outputs, int count, double x, double y, int *output) {
    for (int i = 0; i < count; ++i) {
        FgRect o = outputs[i];
        if (x < o.x || x > o.x + o.width || y < o.y || y > o.y + o.height) continue;
        for (int c = 0; c < FG_CORNER_COUNT; ++c) {
            if (distance(o, c, x, y) >= FG_CORNER_REACH || !fg_corner_active(o, c, outputs, count)) continue;
            if (output) *output = i;
            return c;
        }
    }
    return FG_CORNER_NONE;
}

bool fg_corner_left(FgRect output, FgCorner corner, double x, double y) {
    return distance(output, corner, x, y) > FG_CORNER_LEAVE;
}

static GSettings *desktop_settings(const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    return schema && g_settings_schema_has_key(schema, key) ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

int fg_corner_action(FgCorner corner) {
    if (corner < 0 || corner >= FG_CORNER_COUNT) return -1;
    g_autoptr(GSettings) settings = desktop_settings(fg_corner_keys[corner]);
    if (!settings) return -1;
    g_autofree char *name = g_settings_get_string(settings, fg_corner_keys[corner]);
    for (int a = 0; a < FG_ACT_COUNT; ++a)
        if (g_strcmp0(fg_action_key(a), name) == 0) return a;
    return -1;
}

int fg_corner_delay(void) {
    g_autoptr(GSettings) settings = desktop_settings("hot-corner-delay");
    return settings ? g_settings_get_int(settings, "hot-corner-delay") : 0;
}

bool fg_aside_offset(FgRect w, FgRect o, const FgRect *outputs, int count, int *dx, int *dy) {
    enum { SHADOW = 48 }; /* a window's shadow leaves with it */
    unsigned shared = fg_shared_edges(o, outputs, count);
    bool left_half = w.x + w.width / 2 < o.x + o.width / 2, left = !(shared & FG_EDGE_LEFT);
    bool right = !(shared & FG_EDGE_RIGHT);
    *dx = *dy = 0;
    if (left && (left_half || !right)) *dx = o.x - (w.x + w.width) - SHADOW;
    else if (right) *dx = o.x + o.width - w.x + SHADOW;
    else if (!(shared & FG_EDGE_BOTTOM)) *dy = o.y + o.height - w.y + SHADOW;
    else if (!(shared & FG_EDGE_TOP)) *dy = o.y - (w.y + w.height) - SHADOW;
    else return false;
    return true;
}

bool fg_aside_hides(const int *shown, const int *aside, int count, int only) {
    for (int i = 0; i < count; ++i)
        if ((only < 0 || i == only) && shown[i] && !aside[i]) return true;
    return false;
}

double fg_aside_progress(int64_t elapsed) {
    double t = CLAMP(elapsed / (double)FG_ASIDE_MS, 0., 1.);
    return 1 - (1 - t) * (1 - t) * (1 - t);
}
