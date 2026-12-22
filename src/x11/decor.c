#include "decor.h"
#include "../core/profile-style.h"
#include "../core/palette.h"
#include <cairo-xcb.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/shape.h>

enum { RADIUS = 10, BUTTON = 24, GAP = 8, MARGIN = 10 };

typedef struct { double r, g, b; } Color;

static struct {
    xcb_connection_t *c;
    xcb_screen_t *screen;
    xcb_visualtype_t *visual;
    bool has_shape;
    /* The theme palette: bar, bar when inactive, text, dimmed text, hairline, accent. */
    Color bar, idle, ink, muted, line, accent, on_accent;
    char *font;
} s;

static Color hex(unsigned v) {
    return (Color){((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0, (v & 255) / 255.0};
}

static xcb_visualtype_t *root_visual(xcb_screen_t *screen) {
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem; xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == screen->root_visual) return v.data;
    return NULL;
}

void fg_x11_decor_setup(xcb_connection_t *connection, xcb_screen_t *screen, bool has_shape) {
    s.c = connection;
    s.screen = screen;
    s.visual = root_visual(screen);
    s.has_shape = has_shape;
    fg_x11_decor_style(true, NULL, NULL);
}

void fg_x11_decor_style(bool dark, const FgPalette *p, const char *font) {
    if (!p) p = &fg_palettes[0];
    s.bar = hex(fg_palette_rgb(p, dark, FG_TONE_SURFACE));
    s.idle = hex(fg_palette_rgb(p, dark, dark ? FG_TONE_VIEW : FG_TONE_BACKGROUND));
    s.ink = hex(fg_palette_rgb(p, dark, FG_TONE_INK));
    s.muted = hex(fg_palette_rgb(p, dark, FG_TONE_MUTED));
    s.line = hex(fg_palette_rgb(p, dark, FG_TONE_BORDER));
    s.accent = hex(fg_palette_rgb(p, dark, FG_TONE_ACCENT));
    s.on_accent = hex(fg_palette_rgb(p, dark, FG_TONE_ON_ACCENT));
    g_free(s.font);
    s.font = g_strdup(font && *font ? font : "Sans 10");
}

void fg_x11_decor_create(FgX11Decor *d) {
    memset(d, 0, sizeof(*d));
    d->bar = xcb_generate_id(s.c);
    uint32_t values[] = {XCB_BACK_PIXMAP_NONE, true, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
        XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_LEAVE_WINDOW};
    xcb_create_window(s.c, XCB_COPY_FROM_PARENT, d->bar, s.screen->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                      XCB_CW_BACK_PIXMAP | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
}

void fg_x11_decor_destroy(FgX11Decor *d) {
    if (d->bar) xcb_destroy_window(s.c, d->bar);
    d->bar = XCB_NONE;
    d->shown = false;
}

/* Rounded top corners while the window floats; square when it fills a zone. */
static void shape(FgX11Decor *d) {
    if (!s.has_shape) return;
    int w = d->box.width, h = d->box.height, r = RADIUS;
    if (!d->rounded || w < 4 * r) {
        xcb_shape_mask(s.c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, d->bar, 0, 0, XCB_NONE);
        return;
    }
    xcb_rectangle_t rows[RADIUS + 1];
    int n = 0;
    for (int y = 0; y < r; ++y) {
        int inset = 0;
        while (inset < r && (2 * r - 2 * inset - 1) * (2 * r - 2 * inset - 1) +
                            (2 * r - 2 * y - 1) * (2 * r - 2 * y - 1) > 4 * r * r)
            ++inset;
        rows[n++] = (xcb_rectangle_t){(int16_t)inset, (int16_t)y, (uint16_t)(w - 2 * inset), 1};
    }
    rows[n++] = (xcb_rectangle_t){0, (int16_t)r, (uint16_t)w, (uint16_t)(h - r)};
    xcb_shape_rectangles(s.c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, XCB_CLIP_ORDERING_UNSORTED, d->bar, 0, 0,
                         (uint32_t)n, rows);
}

void fg_x11_decor_place(FgX11Decor *d, FgRect client, bool show, bool rounded) {
    if (!d->bar) return;
    if (!show || client.width < 1) {
        if (d->shown) xcb_unmap_window(s.c, d->bar);
        d->shown = false;
        return;
    }
    FgRect box = {client.x, client.y - FG_DECOR_HEIGHT, client.width, FG_DECOR_HEIGHT};
    bool resized = box.width != d->box.width || rounded != d->rounded;
    if (memcmp(&box, &d->box, sizeof(box)) != 0) {
        uint32_t v[] = {(uint32_t)box.x, (uint32_t)box.y, (uint32_t)box.width, (uint32_t)box.height};
        xcb_configure_window(s.c, d->bar, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                             XCB_CONFIG_WINDOW_HEIGHT, v);
        d->box = box;
    }
    d->rounded = rounded;
    if (resized) shape(d);
    if (!d->shown) xcb_map_window(s.c, d->bar);
    d->shown = true;
}

/* Buttons sit on the right: minimize, maximize, close. */
static FgRect button_box(const FgX11Decor *d, FgDecorButton which) {
    int slot = which == FG_DECOR_CLOSE ? 0 : which == FG_DECOR_MAXIMIZE ? 1 : 2;
    int x = d->box.width - MARGIN - BUTTON - slot * (BUTTON + GAP);
    return (FgRect){x, (FG_DECOR_HEIGHT - BUTTON) / 2, BUTTON, BUTTON};
}

FgDecorButton fg_x11_decor_button_at(const FgX11Decor *d, int x, int y) {
    for (FgDecorButton b = FG_DECOR_MINIMIZE; b <= FG_DECOR_CLOSE; b++) {
        FgRect r = button_box(d, b);
        if (x >= r.x - GAP / 2 && x < r.x + r.width + GAP / 2 && y >= 0 && y < FG_DECOR_HEIGHT) return b;
    }
    return FG_DECOR_NONE;
}

static void source(cairo_t *cr, Color c, double alpha) { cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha); }

/* The usual window icons, drawn as thin strokes on a 10px grid. */
static void glyph(cairo_t *cr, FgDecorButton which, bool maximized, double cx, double cy) {
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    switch (which) {
    case FG_DECOR_MINIMIZE:
        cairo_move_to(cr, cx - 4.5, cy + 3.5);
        cairo_line_to(cr, cx + 4.5, cy + 3.5);
        break;
    case FG_DECOR_MAXIMIZE:
        if (maximized) { /* restore: two overlapping squares */
            cairo_rectangle(cr, cx - 4.5, cy - 2.25, 6.75, 6.75);
            cairo_move_to(cr, cx - 2.25, cy - 4.5);
            cairo_line_to(cr, cx + 4.5, cy - 4.5);
            cairo_line_to(cr, cx + 4.5, cy + 2.25);
        } else {
            cairo_rectangle(cr, cx - 4.5, cy - 4.5, 9, 9);
        }
        break;
    case FG_DECOR_CLOSE:
        cairo_move_to(cr, cx - 4, cy - 4);
        cairo_line_to(cr, cx + 4, cy + 4);
        cairo_move_to(cr, cx + 4, cy - 4);
        cairo_line_to(cr, cx - 4, cy + 4);
        break;
    default:
        return;
    }
    cairo_stroke(cr);
}

void fg_x11_decor_draw(FgX11Decor *d, const char *title, bool active, bool maximized) {
    if (!d->bar || !d->shown || !s.visual) return;
    int w = d->box.width, h = FG_DECOR_HEIGHT;
    cairo_surface_t *surface = cairo_xcb_surface_create(s.c, d->bar, s.visual, w, h);
    cairo_t *cr = cairo_create(surface);
    cairo_push_group(cr);
    source(cr, active ? s.bar : s.idle, 1);
    cairo_paint(cr);
    source(cr, s.line, 1);
    cairo_rectangle(cr, 0, h - 1, w, 1);
    cairo_fill(cr);

    int buttons_left = button_box(d, FG_DECOR_MINIMIZE).x - GAP;
    for (FgDecorButton b = FG_DECOR_MINIMIZE; b <= FG_DECOR_CLOSE; b++) {
        FgRect r = button_box(d, b);
        double cx = r.x + r.width / 2.0, cy = r.y + r.height / 2.0;
        bool lit = d->hover == b || d->pressed == b;
        bool accent = lit && b == FG_DECOR_CLOSE;
        if (lit) {
            cairo_arc(cr, cx, cy, BUTTON / 2.0, 0, 2 * G_PI);
            if (accent) source(cr, s.accent, d->pressed == b ? 0.8 : 1);
            else source(cr, s.ink, d->pressed == b ? 0.18 : 0.10);
            cairo_fill(cr);
        }
        if (accent) source(cr, s.on_accent, 1);
        else source(cr, active ? s.ink : s.muted, 1);
        glyph(cr, b, maximized, cx, cy);
    }

    if (title && *title) {
        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *font = pango_font_description_from_string(s.font);
        pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
        pango_layout_set_font_description(layout, font);
        pango_font_description_free(font);
        pango_layout_set_text(layout, title, -1);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
        /* Centered on the window, but never under the buttons. */
        int room = 2 * (buttons_left - w / 2);
        if (room > 40) {
            pango_layout_set_width(layout, room * PANGO_SCALE);
            pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
            int tw, th;
            pango_layout_get_pixel_size(layout, &tw, &th);
            source(cr, active ? s.ink : s.muted, 1);
            cairo_move_to(cr, (w - room) / 2.0, (h - th) / 2.0);
            pango_cairo_show_layout(cr, layout);
        }
        g_object_unref(layout);
    }
    cairo_pop_group_to_source(cr);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    cairo_surface_destroy(surface);
}

/* ---- Profile borders ---- */

/* Horizontal extent of a rounded rect w x h with corner radius r at row y: [*from, *to). */
static void rounded_span(int w, int h, int r, int y, int *from, int *to) {
    int inset = 0, dy = y < r ? y : y >= h - r ? h - 1 - y : -1;
    if (dy >= 0)
        while (inset < r && (2 * r - 2 * inset - 1) * (2 * r - 2 * inset - 1) +
                            (2 * r - 2 * dy - 1) * (2 * r - 2 * dy - 1) > 4 * r * r)
            ++inset;
    *from = inset;
    *to = w - inset;
}

static void ring_shape(FgX11Ring *ring, int w, int h, int line, int radius) {
    if (!s.has_shape) return;
    int outer_r = ring->inside ? radius : radius + line, inner_r = ring->inside ? (radius > line ? radius - line : 0) : radius;
    xcb_rectangle_t *rows = calloc((size_t)h * 2, sizeof(*rows));
    if (!rows) return;
    int n = 0;
    for (int y = 0; y < h; ++y) {
        int ox0, ox1;
        rounded_span(w, h, outer_r, y, &ox0, &ox1);
        int iy = y - line;
        if (iy < 0 || iy >= h - 2 * line) {
            rows[n++] = (xcb_rectangle_t){(int16_t)ox0, (int16_t)y, (uint16_t)(ox1 - ox0), 1};
            continue;
        }
        int ix0, ix1;
        rounded_span(w - 2 * line, h - 2 * line, inner_r, iy, &ix0, &ix1);
        ix0 += line;
        ix1 += line;
        if (ix0 > ox0) rows[n++] = (xcb_rectangle_t){(int16_t)ox0, (int16_t)y, (uint16_t)(ix0 - ox0), 1};
        if (ox1 > ix1) rows[n++] = (xcb_rectangle_t){(int16_t)ix1, (int16_t)y, (uint16_t)(ox1 - ix1), 1};
    }
    xcb_shape_rectangles(s.c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, XCB_CLIP_ORDERING_UNSORTED, ring->window,
                         0, 0, (uint32_t)n, rows);
    free(rows);
}

void fg_x11_ring_place(FgX11Ring *ring, FgRect visible, bool show, uint32_t color, int radius, bool inside) {
    int line = FG_PROFILE_BORDER_WIDTH;
    if (!show || visible.width < 4 * line || visible.height < 4 * line || !s.has_shape) {
        if (ring->shown) xcb_unmap_window(s.c, ring->window);
        ring->shown = false;
        return;
    }
    if (!ring->window) {
        ring->window = xcb_generate_id(s.c);
        uint32_t values[] = {color, true};
        xcb_create_window(s.c, XCB_COPY_FROM_PARENT, ring->window, s.screen->root, 0, 0, 1, 1, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                          XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, values);
        /* No input region: clicks on the line reach the window under it. */
        xcb_shape_rectangles(s.c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, ring->window,
                             0, 0, 0, NULL);
        ring->color = color;
        ring->box = (FgRect){0, 0, 0, 0};
    }
    FgRect box = inside ? visible : (FgRect){visible.x - line, visible.y - line, visible.width + 2 * line,
                                             visible.height + 2 * line};
    bool reshape = box.width != ring->box.width || box.height != ring->box.height || radius != ring->radius ||
                   inside != ring->inside;
    if (memcmp(&box, &ring->box, sizeof(box)) != 0) {
        uint32_t v[] = {(uint32_t)box.x, (uint32_t)box.y, (uint32_t)box.width, (uint32_t)box.height};
        xcb_configure_window(s.c, ring->window, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                             XCB_CONFIG_WINDOW_HEIGHT, v);
        ring->box = box;
    }
    ring->inside = inside;
    ring->radius = radius;
    if (reshape) ring_shape(ring, box.width, box.height, line, radius);
    if (color != ring->color) {
        xcb_change_window_attributes(s.c, ring->window, XCB_CW_BACK_PIXEL, &color);
        xcb_clear_area(s.c, false, ring->window, 0, 0, 0, 0);
        ring->color = color;
    }
    if (!ring->shown) xcb_map_window(s.c, ring->window);
    ring->shown = true;
}

void fg_x11_ring_destroy(FgX11Ring *ring) {
    if (ring->window) xcb_destroy_window(s.c, ring->window);
    memset(ring, 0, sizeof(*ring));
}
