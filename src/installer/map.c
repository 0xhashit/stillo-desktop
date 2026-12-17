#include "map.h"
#include "../core/appearance.h"

#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef STILLO_INSTALLER_CSS
#define STILLO_INSTALLER_CSS "/usr/share/stillo/installer.css"
#endif

typedef struct {
    int count;
    int16_t *xy; /* lon, lat in hundredths of a degree */
} Ring;

static Ring *land;
static int nland;
static int *land_breaks; /* index of the first ring of each polygon, then nland */
static int nland_polys;
static Ring *borders;
static int nborders;
static gboolean loaded;
static gboolean failed;

/* Drop the antarctic cap. It becomes a featureless bar, and no listed city sits on it. */
static const double lat_north = 84;
static const double lat_south = -58;

static void project(double lon, double lat, double left, double top, double mw, double mh, double *x, double *y) {
    *x = left + (lon + 180.0) / 360.0 * mw;
    *y = top + (lat_north - lat) / (lat_north - lat_south) * mh;
}

static void map_rect(int width, int height, double *left, double *top, double *mw, double *mh) {
    double aspect = 360.0 / (lat_north - lat_south);
    double mw0 = width;
    double mh0 = width / aspect;
    if (mh0 > height) {
        mh0 = height;
        mw0 = height * aspect;
    }
    *left = (width - mw0) / 2.0;
    *top = (height - mh0) / 2.0;
    *mw = mw0;
    *mh = mh0;
}

static gboolean read_fully(FILE *file, void *dst, size_t bytes) {
    return fread(dst, 1, bytes, file) == bytes;
}

static gboolean read_ring(FILE *file, Ring *ring) {
    uint32_t count = 0;
    if (!read_fully(file, &count, sizeof count) || count < 2 || count > 200000)
        return FALSE;
    ring->count = (int)count;
    ring->xy = g_new(int16_t, count * 2);
    return read_fully(file, ring->xy, count * 2 * sizeof(int16_t));
}

static void load_map(void) {
    if (loaded || failed)
        return;
    char path[1024];
    const char *slash = strrchr(STILLO_INSTALLER_CSS, '/');
    if (slash)
        snprintf(path, sizeof path, "%.*s/world.map", (int)(slash - STILLO_INSTALLER_CSS), STILLO_INSTALLER_CSS);
    else
        snprintf(path, sizeof path, "/usr/share/stillo/world.map");
    FILE *file = fopen(path, "rb");
    if (!file)
        file = fopen("/usr/share/stillo/world.map", "rb");
    if (!file) {
        failed = TRUE;
        return;
    }
    char magic[4];
    uint16_t version = 0;
    uint32_t npolys = 0;
    if (!read_fully(file, magic, 4) || memcmp(magic, "SMAP", 4) != 0 || !read_fully(file, &version, 2) || version != 1 ||
        !read_fully(file, &npolys, 4)) {
        failed = TRUE;
        fclose(file);
        return;
    }
    GArray *rings = g_array_new(FALSE, FALSE, sizeof(Ring));
    land_breaks = g_new(int, npolys + 1);
    nland_polys = (int)npolys;
    for (uint32_t p = 0; p < npolys; p++) {
        uint16_t nrings = 0;
        land_breaks[p] = (int)rings->len;
        if (!read_fully(file, &nrings, 2)) {
            failed = TRUE;
            break;
        }
        for (uint16_t r = 0; r < nrings; r++) {
            Ring ring;
            if (!read_ring(file, &ring)) {
                failed = TRUE;
                break;
            }
            g_array_append_val(rings, ring);
        }
        if (failed)
            break;
    }
    land_breaks[npolys] = (int)rings->len;
    nland = (int)rings->len;
    land = (Ring *)g_array_free(rings, FALSE);
    uint32_t nlines = 0;
    if (!failed && read_fully(file, &nlines, 4)) {
        borders = g_new(Ring, nlines);
        nborders = (int)nlines;
        for (uint32_t i = 0; i < nlines; i++) {
            if (!read_ring(file, &borders[i])) {
                failed = TRUE;
                break;
            }
        }
    } else {
        failed = TRUE;
    }
    fclose(file);
    loaded = !failed;
}

static void trace_ring(cairo_t *cr, const Ring *ring, double left, double top, double mw, double mh) {
    double x, y;
    project(ring->xy[0] / 100.0, ring->xy[1] / 100.0, left, top, mw, mh, &x, &y);
    cairo_move_to(cr, x, y);
    for (int i = 1; i < ring->count; i++) {
        project(ring->xy[i * 2] / 100.0, ring->xy[i * 2 + 1] / 100.0, left, top, mw, mh, &x, &y);
        cairo_line_to(cr, x, y);
    }
    cairo_close_path(cr);
}

void map_draw(cairo_t *cr, int width, int height, const Zone **cities, guint count, const Zone *selected, gboolean light) {
    load_map();
    double radius = 11;
    cairo_save(cr);
    cairo_new_sub_path(cr);
    cairo_arc(cr, width - radius, radius, radius, -G_PI / 2, 0);
    cairo_arc(cr, width - radius, height - radius, radius, 0, G_PI / 2);
    cairo_arc(cr, radius, height - radius, radius, G_PI / 2, G_PI);
    cairo_arc(cr, radius, radius, radius, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_clip(cr);

    cairo_pattern_t *ocean = cairo_pattern_create_linear(0, 0, 0, height);
    if (light) {
        cairo_pattern_add_color_stop_rgb(ocean, 0, 0.98, 0.96, 0.95);
        cairo_pattern_add_color_stop_rgb(ocean, 1, 0.91, 0.87, 0.90);
    } else {
        cairo_pattern_add_color_stop_rgb(ocean, 0, 0.165, 0.165, 0.175);
        cairo_pattern_add_color_stop_rgb(ocean, 1, 0.125, 0.125, 0.135);
    }
    cairo_set_source(cr, ocean);
    cairo_paint(cr);
    cairo_pattern_destroy(ocean);

    double left, top, mw, mh;
    map_rect(width, height, &left, &top, &mw, &mh);
    if (loaded) {
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_new_path(cr);
        for (int p = 0; p < nland_polys; p++) {
            for (int r = land_breaks[p]; r < land_breaks[p + 1]; r++)
                trace_ring(cr, &land[r], left, top, mw, mh);
        }
        if (light) cairo_set_source_rgb(cr, 0.69, 0.61, 0.66);
        else cairo_set_source_rgb(cr, 0.36, 0.36, 0.38);
        cairo_fill(cr);

        cairo_set_source_rgba(cr, 0.12, 0.12, 0.13, 0.55);
        cairo_set_line_width(cr, 0.7);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int i = 0; i < nborders; i++) {
            const Ring *ring = &borders[i];
            double x, y;
            project(ring->xy[0] / 100.0, ring->xy[1] / 100.0, left, top, mw, mh, &x, &y);
            cairo_move_to(cr, x, y);
            for (int k = 1; k < ring->count; k++) {
                project(ring->xy[k * 2] / 100.0, ring->xy[k * 2 + 1] / 100.0, left, top, mw, mh, &x, &y);
                cairo_line_to(cr, x, y);
            }
            cairo_stroke(cr);
        }
    }

    for (guint i = 0; i < count; i++) {
        if (selected && g_strcmp0(cities[i]->name, selected->name) == 0)
            continue;
        double x, y;
        project(cities[i]->lon, cities[i]->lat, left, top, mw, mh, &x, &y);
        cairo_set_source_rgba(cr, 0.05, 0.05, 0.06, 0.35);
        cairo_arc(cr, x, y, 2.4, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.92, 0.92, 0.94, 0.55);
        cairo_arc(cr, x, y, 1.4, 0, 2 * G_PI);
        cairo_fill(cr);
    }
    if (selected) {
        double x, y;
        project(selected->lon, selected->lat, left, top, mw, mh, &x, &y);
        GdkRGBA pin;
        gdk_rgba_parse(&pin, STILLO_UBUNTU_THEME ? "#e95420" : "#0a84ff");
        cairo_set_source_rgba(cr, pin.red, pin.green, pin.blue, 0.35);
        cairo_arc(cr, x, y, 11, 0, 2 * G_PI);
        cairo_fill(cr);
        gdk_cairo_set_source_rgba(cr, &pin);
        cairo_arc(cr, x, y, 5.5, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_arc(cr, x, y, 2.2, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_select_font_face(cr, STILLO_UBUNTU_THEME ? "Ubuntu Sans" : "Inter", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 13);
        cairo_text_extents_t ext;
        cairo_text_extents(cr, selected->city, &ext);
        double tx = x + 12;
        if (tx + ext.width > left + mw - 8)
            tx = x - 12 - ext.width;
        double ty = y - 8;
        cairo_set_source_rgba(cr, 0.08, 0.08, 0.09, 0.82);
        double bx = tx - 7, by = ty - ext.height - 4, bw = ext.width + 14, bh = ext.height + 10, br = bh / 2;
        cairo_new_sub_path(cr);
        cairo_arc(cr, bx + bw - br, by + br, br, -G_PI / 2, G_PI / 2);
        cairo_arc(cr, bx + br, by + br, br, G_PI / 2, 3 * G_PI / 2);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_move_to(cr, tx, ty);
        cairo_show_text(cr, selected->city);
    }
    cairo_restore(cr);
}

const Zone *map_pick(int width, int height, double px, double py, const Zone **cities, guint count) {
    double left, top, mw, mh;
    map_rect(width, height, &left, &top, &mw, &mh);
    const Zone *best = NULL;
    double best_d = 12 * 12;
    for (guint i = 0; i < count; i++) {
        double x, y;
        project(cities[i]->lon, cities[i]->lat, left, top, mw, mh, &x, &y);
        double d = (x - px) * (x - px) + (y - py) * (y - py);
        if (d < best_d) {
            best_d = d;
            best = cities[i];
        }
    }
    return best;
}
