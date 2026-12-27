/* The capture overlay: the frozen screens, a selection with handles, window and screen highlights, and the
 * capture bar (in the manner of macOS's Screenshot toolbar). */
#include "shot.h"
#include <gtk-layer-shell.h>
#include <math.h>
#include <string.h>

enum { EDGE_LEFT = 1, EDGE_RIGHT = 2, EDGE_TOP = 4, EDGE_BOTTOM = 8, EDGE_MOVE = 16 };
#define HANDLE 9.0
#define MIN_SELECTION 4

typedef struct {
    GtkWidget *window, *area;
    ShotScreen *screen;
    GdkMonitor *monitor;
    /* The frozen screen resampled once to the window's own buffer scale, plain and dimmed, so that
     * a drag only copies pixels instead of rescaling the whole screen on every pointer motion. */
    cairo_surface_t *plain, *dimmed;
    int cache_scale;
    const char *cursor;  /* the cursor name last set, so motion doesn't reset the cursor every event */
} Surface;

static struct {
    bool open, bar, dragging, moved, grabbed;
    ShotCapture *capture;
    ShotMode mode;
    ShotChosen done;
    gpointer data;
    GPtrArray *surfaces;
    GdkRectangle sel;     /* the selection; width 0 when there is none */
    unsigned drag_edges;  /* what a drag changes */
    double press_x, press_y;
    GdkRectangle press_sel;
    double px, py;        /* pointer, layout coordinates */
    GtkWidget *capture_button, *mode_buttons[5];
    GtkWidget *bar_host;
} ov;

bool shot_overlay_active(void) {
    return ov.open;
}

static void redraw(void) {
    for (guint i = 0; ov.surfaces && i < ov.surfaces->len; ++i)
        gtk_widget_queue_draw(((Surface *)ov.surfaces->pdata[i])->area);
}

/* Repaints only a part of the layout (layout coordinates) on the screens it touches. */
static void redraw_box(GdkRectangle box) {
    if (box.width <= 0 || box.height <= 0) return;
    for (guint i = 0; ov.surfaces && i < ov.surfaces->len; ++i) {
        Surface *s = ov.surfaces->pdata[i];
        GdkRectangle part;
        if (!gdk_rectangle_intersect(&box, &s->screen->geo, &part)) continue;
        gtk_widget_queue_draw_area(s->area, part.x - s->screen->geo.x, part.y - s->screen->geo.y, part.width, part.height);
    }
}

static void surface_drop_cache(Surface *s) {
    g_clear_pointer(&s->plain, cairo_surface_destroy);
    g_clear_pointer(&s->dimmed, cairo_surface_destroy);
}

static bool selecting(void) {
    return ov.mode == SHOT_MODE_SELECTION || ov.mode == SHOT_MODE_RECORD_SELECTION;
}

static GdkRectangle layout_bounds(void) {
    GdkRectangle all = {0};
    for (guint i = 0; i < ov.capture->screens->len; ++i) {
        ShotScreen *s = ov.capture->screens->pdata[i];
        if (i == 0) all = s->geo;
        else gdk_rectangle_union(&all, &s->geo, &all);
    }
    return all;
}

static ShotWindow *window_at(double x, double y) {
    for (guint i = 0; i < ov.capture->windows->len; ++i) {
        ShotWindow *w = &g_array_index(ov.capture->windows, ShotWindow, i);
        if (x >= w->box.x && y >= w->box.y && x < w->box.x + w->box.width && y < w->box.y + w->box.height) return w;
    }
    return NULL;
}

static void update_capture_button(void) {
    if (!ov.capture_button) return;
    gtk_button_set_label(GTK_BUTTON(ov.capture_button), shot_mode_records(ov.mode) ? "Record" : "Capture");
    gtk_widget_set_sensitive(ov.capture_button, !selecting() || ov.sel.width >= MIN_SELECTION);
}

/* ---- Finishing ---- */

void shot_overlay_close(void) {
    if (!ov.open) return;
    ov.open = false;
    if (ov.grabbed) gdk_seat_ungrab(gdk_display_get_default_seat(gdk_display_get_default()));
    ov.grabbed = false;
    GPtrArray *surfaces = ov.surfaces;
    ov.surfaces = NULL;
    ov.capture_button = NULL;
    memset(ov.mode_buttons, 0, sizeof(ov.mode_buttons));
    for (guint i = 0; i < surfaces->len; ++i) {
        Surface *s = surfaces->pdata[i];
        gtk_widget_destroy(s->window);
        surface_drop_cache(s);
        g_free(s);
    }
    g_ptr_array_unref(surfaces);
    gdk_display_flush(gdk_display_get_default());
}

static void finish(ShotMode mode, GdkRectangle box, const char *output) {
    ShotChosen done = ov.done;
    gpointer data = ov.data;
    if (selecting() && ov.sel.width >= MIN_SELECTION) {
        GVariant *v = g_variant_new("(iiii)", ov.sel.x, ov.sel.y, ov.sel.width, ov.sel.height);
        if (shot_settings()) g_settings_set_value(shot_settings(), "selection", v);
        else g_variant_unref(g_variant_ref_sink(v));
    }
    shot_overlay_close();
    done(mode, box, output, data);
}

static void cancel(void) {
    finish(ov.mode, (GdkRectangle){0}, NULL);
}

static void take(void) {
    ShotScreen *screen = shot_capture_screen_at(ov.capture, (int)ov.px, (int)ov.py);
    switch (ov.mode) {
    case SHOT_MODE_SCREEN:
    case SHOT_MODE_RECORD_SCREEN:
        if (screen) finish(ov.mode, screen->geo, screen->name);
        break;
    case SHOT_MODE_WINDOW: {
        ShotWindow *w = window_at(ov.px, ov.py);
        if (w) finish(ov.mode, shot_rect_intersect(w->box, layout_bounds()), NULL);
        break;
    }
    case SHOT_MODE_SELECTION:
        if (ov.sel.width >= MIN_SELECTION && ov.sel.height >= MIN_SELECTION) finish(ov.mode, ov.sel, NULL);
        break;
    case SHOT_MODE_RECORD_SELECTION:
        if (ov.sel.width >= MIN_SELECTION && ov.sel.height >= MIN_SELECTION) {
            /* A recording stays on one display: the one holding most of the selection. */
            ShotScreen *best = NULL;
            int area = 0;
            for (guint i = 0; i < ov.capture->screens->len; ++i) {
                ShotScreen *s = ov.capture->screens->pdata[i];
                GdkRectangle part = shot_rect_intersect(s->geo, ov.sel);
                if (part.width * part.height > area) { area = part.width * part.height; best = s; }
            }
            if (best) finish(ov.mode, shot_rect_intersect(best->geo, ov.sel), best->name);
        }
        break;
    }
}

/* ---- Drawing ---- */

static void draw_label(cairo_t *cr, double x, double y, const char *text, double max_x, double max_y) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Inter, Sans 10");
    pango_font_description_set_weight(font, PANGO_WEIGHT_MEDIUM);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, text, -1);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    double w = tw + 16, h = th + 8;
    if (x + w > max_x) x = max_x - w - 4;
    if (y + h > max_y) y = max_y - h - 4;
    if (x < 4) x = 4;
    if (y < 4) y = 4;
    shot_rounded_rect(cr, x, y, w, h, h / 2);
    cairo_set_source_rgba(cr, 0.1, 0.1, 0.11, 0.82);
    cairo_fill(cr);
    cairo_move_to(cr, x + 8, y + 4);
    cairo_set_source_rgb(cr, 1, 1, 1);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

static void draw_handle(cairo_t *cr, double x, double y) {
    cairo_arc(cr, x, y, 4.5, 0, 2 * G_PI);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

static void ensure_cache(GtkWidget *area, Surface *s) {
    GdkWindow *win = gtk_widget_get_window(area);
    int scale = win ? gdk_window_get_scale_factor(win) : 1;
    if (s->plain && s->cache_scale == scale) return;
    surface_drop_cache(s);
    s->cache_scale = scale;
    GdkRectangle g = s->screen->geo;
    for (int dim = 0; dim < 2; ++dim) {
        /* Unlike the other similar-surface calls, this one takes its size in device pixels. */
        cairo_surface_t *c = win ? gdk_window_create_similar_image_surface(win, CAIRO_FORMAT_RGB24, g.width * scale,
                                                                           g.height * scale, scale)
                                 : cairo_image_surface_create(CAIRO_FORMAT_RGB24, g.width, g.height);
        cairo_t *cr = cairo_create(c);
        if (s->screen->image) {
            cairo_set_source_surface(cr, s->screen->image, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        } else {
            cairo_set_source_rgb(cr, 0, 0, 0);
        }
        cairo_paint(cr);
        if (dim) {
            cairo_set_source_rgba(cr, 0, 0, 0, 0.38);
            cairo_paint(cr);
        }
        cairo_destroy(cr);
        if (dim) s->dimmed = c;
        else s->plain = c;
    }
}

static gboolean draw(GtkWidget *area, cairo_t *cr, Surface *s) {
    GdkRectangle g = s->screen->geo;
    ensure_cache(area, s);
    if (selecting()) {
        /* Dimmed everywhere, the plain screen inside the selection: two copies, no blending. */
        cairo_set_source_surface(cr, s->dimmed, 0, 0);
        cairo_paint(cr);
        if (ov.sel.width > 0) {
            cairo_save(cr);
            cairo_rectangle(cr, ov.sel.x - g.x, ov.sel.y - g.y, ov.sel.width, ov.sel.height);
            cairo_clip(cr);
            cairo_set_source_surface(cr, s->plain, 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);
        }
    } else {
        cairo_set_source_surface(cr, s->plain, 0, 0);
        cairo_paint(cr);
    }
    cairo_translate(cr, -g.x, -g.y);  /* from here on, layout coordinates */
    if (selecting()) {
        if (ov.sel.width > 0) {
            GdkRectangle r = ov.sel;
            cairo_set_line_width(cr, 1);
            cairo_rectangle(cr, r.x - 0.5, r.y - 0.5, r.width + 1, r.height + 1);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.3);
            cairo_stroke(cr);
            cairo_rectangle(cr, r.x + 0.5, r.y + 0.5, r.width - 1, r.height - 1);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
            static const double dash[] = {5, 3};
            if (ov.bar && !ov.dragging) cairo_set_dash(cr, dash, 2, 0);
            cairo_stroke(cr);
            cairo_set_dash(cr, NULL, 0, 0);
            if (ov.bar && !ov.dragging) {
                double xs[] = {r.x, r.x + r.width / 2., r.x + r.width};
                double ys[] = {r.y, r.y + r.height / 2., r.y + r.height};
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j)
                        if (i != 1 || j != 1) draw_handle(cr, xs[i], ys[j]);
            }
            if (ov.dragging || !ov.bar) {
                char text[64];
                double scale = s->screen->scale;
                g_snprintf(text, sizeof(text), "%d × %d", (int)lround(r.width * scale), (int)lround(r.height * scale));
                draw_label(cr, r.x + r.width + 8, r.y + r.height + 8, text, g.x + g.width, g.y + g.height);
            }
        }
    } else if (ov.mode == SHOT_MODE_WINDOW) {
        ShotWindow *w = window_at(ov.px, ov.py);
        if (w) {
            cairo_rectangle(cr, w->box.x, w->box.y, w->box.width, w->box.height);
            cairo_set_source_rgba(cr, 0.25, 0.55, 1.0, 0.28);
            cairo_fill(cr);
            if (w->title && *w->title && shot_rect_intersect(w->box, g).width > 0)
                draw_label(cr, w->box.x + 12, w->box.y + 12, w->title, g.x + g.width, g.y + g.height);
        } else {
            cairo_rectangle(cr, g.x, g.y, g.width, g.height);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
            cairo_fill(cr);
        }
    } else {
        ShotScreen *at = shot_capture_screen_at(ov.capture, (int)ov.px, (int)ov.py);
        if (at != s->screen) {
            cairo_rectangle(cr, g.x, g.y, g.width, g.height);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.42);
            cairo_fill(cr);
        } else {
            cairo_rectangle(cr, g.x + 1.5, g.y + 1.5, g.width - 3, g.height - 3);
            cairo_set_source_rgba(cr, 0.25, 0.55, 1.0, 0.9);
            cairo_set_line_width(cr, 3);
            cairo_stroke(cr);
            if (ov.mode == SHOT_MODE_RECORD_SCREEN || ov.capture->screens->len > 1)
                draw_label(cr, g.x + g.width / 2. - 80, g.y + g.height / 2. - 14,
                           ov.mode == SHOT_MODE_RECORD_SCREEN ? "Click to record this display" :
                                                                "Click to capture this display",
                           g.x + g.width, g.y + g.height);
        }
    }
    return TRUE;
}

/* ---- Pointer ---- */

static unsigned hit(double x, double y) {
    if (ov.sel.width <= 0 || !ov.bar) return 0;
    GdkRectangle r = ov.sel;
    unsigned edges = 0;
    bool in_y = y > r.y - HANDLE && y < r.y + r.height + HANDLE;
    bool in_x = x > r.x - HANDLE && x < r.x + r.width + HANDLE;
    if (in_y && fabs(x - r.x) < HANDLE) edges |= EDGE_LEFT;
    else if (in_y && fabs(x - (r.x + r.width)) < HANDLE) edges |= EDGE_RIGHT;
    if (in_x && fabs(y - r.y) < HANDLE) edges |= EDGE_TOP;
    else if (in_x && fabs(y - (r.y + r.height)) < HANDLE) edges |= EDGE_BOTTOM;
    if (!edges && x > r.x && x < r.x + r.width && y > r.y && y < r.y + r.height) edges = EDGE_MOVE;
    return edges;
}

static const char *cursor_name(unsigned edges) {
    switch (edges) {
    case EDGE_LEFT | EDGE_TOP: return "nw-resize";
    case EDGE_RIGHT | EDGE_BOTTOM: return "se-resize";
    case EDGE_RIGHT | EDGE_TOP: return "ne-resize";
    case EDGE_LEFT | EDGE_BOTTOM: return "sw-resize";
    case EDGE_LEFT: return "w-resize";
    case EDGE_RIGHT: return "e-resize";
    case EDGE_TOP: return "n-resize";
    case EDGE_BOTTOM: return "s-resize";
    case EDGE_MOVE: return ov.dragging ? "grabbing" : "grab";
    default: return "crosshair";
    }
}

static void set_cursor(Surface *s, unsigned edges) {
    GdkWindow *w = gtk_widget_get_window(s->area);
    if (!w) return;
    const char *name = selecting() ? cursor_name(edges) : "default";
    if (s->cursor && !strcmp(s->cursor, name)) return;
    s->cursor = name;
    GdkCursor *c = gdk_cursor_new_from_name(gdk_window_get_display(w), name);
    if (!c) c = gdk_cursor_new_from_name(gdk_window_get_display(w), "crosshair");
    gdk_window_set_cursor(w, c);
    if (c) g_object_unref(c);
}

static void clamp_selection(GdkRectangle *r) {
    GdkRectangle all = layout_bounds();
    *r = shot_rect_intersect(*r, all);
}

/* What drawing a selection touches: its border and handles, and the size label near its corner. */
static GdkRectangle selection_extent(GdkRectangle r) {
    if (r.width <= 0) return (GdkRectangle){0};
    GdkRectangle box = {r.x - 8, r.y - 8, r.width + 16, r.height + 16};
    GdkRectangle label = {r.x + r.width - 240, r.y + r.height - 70, 480, 140};
    gdk_rectangle_union(&box, &label, &box);
    return box;
}

static gboolean motion(GtkWidget *area, GdkEventMotion *e, Surface *s) {
    (void)area;
    double old_px = ov.px, old_py = ov.py;
    GdkRectangle old_sel = ov.sel;
    ov.px = s->screen->geo.x + e->x;
    ov.py = s->screen->geo.y + e->y;
    if (ov.dragging && selecting()) {
        double dx = ov.px - ov.press_x, dy = ov.py - ov.press_y;
        if (fabs(dx) > 2 || fabs(dy) > 2) ov.moved = true;
        GdkRectangle r = ov.press_sel;
        if (!ov.drag_edges) {
            /* Round both corners the same way, so the corner under the pointer moves and the other stays put. */
            int ax = (int)lround(ov.press_x), ay = (int)lround(ov.press_y);
            int bx = (int)lround(ov.px), by = (int)lround(ov.py);
            r = (GdkRectangle){MIN(ax, bx), MIN(ay, by), abs(bx - ax), abs(by - ay)};
            if (e->state & GDK_SHIFT_MASK) {
                int side = MAX(r.width, r.height);
                r = (GdkRectangle){bx < ax ? ax - side : ax, by < ay ? ay - side : ay, side, side};
            }
        } else if (ov.drag_edges == EDGE_MOVE) {
            GdkRectangle all = layout_bounds();
            r.x = CLAMP(ov.press_sel.x + (int)lround(dx), all.x, all.x + all.width - r.width);
            r.y = CLAMP(ov.press_sel.y + (int)lround(dy), all.y, all.y + all.height - r.height);
        } else {
            int x0 = r.x, y0 = r.y, x1 = r.x + r.width, y1 = r.y + r.height;
            int ix = (int)lround(dx), iy = (int)lround(dy);
            if (ov.drag_edges & EDGE_LEFT) x0 += ix;
            if (ov.drag_edges & EDGE_RIGHT) x1 += ix;
            if (ov.drag_edges & EDGE_TOP) y0 += iy;
            if (ov.drag_edges & EDGE_BOTTOM) y1 += iy;
            r = (GdkRectangle){MIN(x0, x1), MIN(y0, y1), abs(x1 - x0), abs(y1 - y0)};
        }
        clamp_selection(&r);
        ov.sel = r;
        if (!gdk_rectangle_equal(&old_sel, &r)) {
            update_capture_button();
            GdkRectangle a = selection_extent(old_sel), b = selection_extent(r);
            if (a.width <= 0) a = b;
            if (b.width > 0) gdk_rectangle_union(&a, &b, &a);
            redraw_box(a);
        }
        return TRUE;
    }
    set_cursor(s, hit(ov.px, ov.py));
    if (ov.mode == SHOT_MODE_WINDOW) {
        ShotWindow *was = window_at(old_px, old_py), *now = window_at(ov.px, ov.py);
        if (was != now) redraw();
    } else if (!selecting()) {
        if (shot_capture_screen_at(ov.capture, (int)old_px, (int)old_py) != shot_capture_screen_at(ov.capture, (int)ov.px, (int)ov.py))
            redraw();
    }
    return TRUE;
}

static gboolean press(GtkWidget *area, GdkEventButton *e, Surface *s) {
    (void)area;
    ov.px = s->screen->geo.x + e->x;
    ov.py = s->screen->geo.y + e->y;
    if (e->button == 3) {
        cancel();
        return TRUE;
    }
    if (e->button != 1) return TRUE;
    if (!selecting()) {
        if (e->type == GDK_BUTTON_PRESS) take();
        return TRUE;
    }
    if (e->type == GDK_2BUTTON_PRESS) {
        if (hit(ov.px, ov.py) == EDGE_MOVE) take();
        return TRUE;
    }
    if (e->type != GDK_BUTTON_PRESS) return TRUE;
    ov.dragging = true;
    ov.moved = false;
    ov.press_x = ov.px;
    ov.press_y = ov.py;
    ov.drag_edges = hit(ov.px, ov.py);
    ov.press_sel = ov.sel;
    set_cursor(s, ov.drag_edges);
    redraw();
    return TRUE;
}

static gboolean release(GtkWidget *area, GdkEventButton *e, Surface *s) {
    (void)area;
    if (e->button != 1 || !ov.dragging) return TRUE;
    ov.px = s->screen->geo.x + e->x;
    ov.py = s->screen->geo.y + e->y;
    ov.dragging = false;
    if (!ov.drag_edges && !ov.moved) {
        /* A click without a drag: without the bar it takes the window below, as on macOS. */
        if (!ov.bar) {
            ShotWindow *w = window_at(ov.px, ov.py);
            if (w) {
                ov.mode = SHOT_MODE_WINDOW;
                take();
                return TRUE;
            }
        }
        ov.sel = ov.press_sel;
    }
    if (!ov.bar && ov.sel.width >= MIN_SELECTION && ov.sel.height >= MIN_SELECTION) {
        take();
        return TRUE;
    }
    update_capture_button();
    set_cursor(s, hit(ov.px, ov.py));
    redraw();
    return TRUE;
}

/* ---- Keys ---- */

static void set_mode(ShotMode mode) {
    ov.mode = mode;
    if (ov.mode_buttons[mode] && !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ov.mode_buttons[mode])))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ov.mode_buttons[mode]), TRUE);
    if (ov.bar) shot_setting_set_int("mode", mode);
    update_capture_button();
    for (guint i = 0; ov.surfaces && i < ov.surfaces->len; ++i) set_cursor(ov.surfaces->pdata[i], 0);
    redraw();
}

static gboolean key(GtkWidget *widget, GdkEventKey *e, gpointer data) {
    (void)widget; (void)data;
    switch (e->keyval) {
    case GDK_KEY_Escape: cancel(); return TRUE;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: take(); return TRUE;
    case GDK_KEY_space:
        if (ov.mode == SHOT_MODE_SELECTION) set_mode(SHOT_MODE_WINDOW);
        else if (ov.mode == SHOT_MODE_WINDOW) set_mode(SHOT_MODE_SELECTION);
        return TRUE;
    case GDK_KEY_Print: cancel(); return TRUE;
    default: break;
    }
    if (ov.bar && e->keyval >= GDK_KEY_1 && e->keyval <= GDK_KEY_5 && !(e->state & GDK_MODIFIER_MASK & ~GDK_MOD2_MASK)) {
        set_mode((ShotMode)(e->keyval - GDK_KEY_1));
        return TRUE;
    }
    return FALSE;
}

/* ---- The bar ---- */

/* The mode icons, drawn so they look the same under every icon theme. */
static gboolean draw_mode_icon(GtkWidget *w, cairo_t *cr, gpointer data) {
    ShotMode mode = (ShotMode)GPOINTER_TO_INT(data);
    int width = gtk_widget_get_allocated_width(w), height = gtk_widget_get_allocated_height(w);
    GdkRGBA fg;
    gtk_style_context_get_color(gtk_widget_get_style_context(w), gtk_widget_get_state_flags(w), &fg);
    gdk_cairo_set_source_rgba(cr, &fg);
    cairo_set_line_width(cr, 1.6);
    double x = (width - 26) / 2. + 0.5, y = (height - 18) / 2. + 0.5, iw = 25, ih = 17;
    switch (mode) {
    case SHOT_MODE_SCREEN:
    case SHOT_MODE_RECORD_SCREEN:
        shot_rounded_rect(cr, x, y, iw, ih, 2.5);
        if (mode == SHOT_MODE_SCREEN) {
            cairo_fill(cr);
        } else {
            cairo_stroke(cr);
            cairo_arc(cr, x + iw / 2, y + ih / 2, 4, 0, 2 * G_PI);
            cairo_fill(cr);
        }
        break;
    case SHOT_MODE_WINDOW:
        shot_rounded_rect(cr, x + 3, y + 2, iw - 6, ih - 4, 2);
        cairo_stroke(cr);
        cairo_rectangle(cr, x + 3, y + 2, iw - 6, 3.5);
        cairo_fill(cr);
        break;
    case SHOT_MODE_SELECTION:
    case SHOT_MODE_RECORD_SELECTION: {
        static const double dash[] = {2.5, 2};
        cairo_set_dash(cr, dash, 2, 0);
        cairo_rectangle(cr, x + 1, y + 1, iw - 2, ih - 2);
        cairo_stroke(cr);
        cairo_set_dash(cr, NULL, 0, 0);
        if (mode == SHOT_MODE_RECORD_SELECTION) {
            cairo_arc(cr, x + iw / 2, y + ih / 2, 4, 0, 2 * G_PI);
            cairo_fill(cr);
        } else {
            cairo_rectangle(cr, x + 6, y + 5, iw - 12, ih - 10);
            cairo_fill(cr);
        }
        break;
    }
    }
    return TRUE;
}

static void mode_toggled(GtkToggleButton *button, gpointer data) {
    if (gtk_toggle_button_get_active(button) && ov.open) set_mode((ShotMode)GPOINTER_TO_INT(data));
}

static GtkWidget *mode_button(GSList **group, ShotMode mode, const char *tip) {
    GtkWidget *b = gtk_radio_button_new(*group);
    *group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
    GtkWidget *icon = gtk_drawing_area_new();
    gtk_widget_set_size_request(icon, 30, 22);
    g_signal_connect(icon, "draw", G_CALLBACK(draw_mode_icon), GINT_TO_POINTER(mode));
    gtk_container_add(GTK_CONTAINER(b), icon);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "fg-shot-mode");
    gtk_widget_set_can_focus(b, FALSE);
    ov.mode_buttons[mode] = b;
    g_signal_connect(b, "toggled", G_CALLBACK(mode_toggled), GINT_TO_POINTER(mode));
    return b;
}

static void timer_toggled(GtkToggleButton *b, gpointer data) {
    if (gtk_toggle_button_get_active(b)) shot_setting_set_int("timer", GPOINTER_TO_INT(data));
}

static void bool_toggled(GtkToggleButton *b, gpointer key) {
    shot_setting_set_bool(key, gtk_toggle_button_get_active(b));
}

static GtkWidget *section_title(const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-shot-section");
    return l;
}

static GtkWidget *options_menu(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_pack_start(GTK_BOX(box), section_title("Timer"), FALSE, FALSE, 0);
    static const int timers[] = {0, 5, 10};
    static const char *const names[] = {"None", "5 Seconds", "10 Seconds"};
    GSList *group = NULL;
    int current = shot_setting_int("timer", 0);
    for (int i = 0; i < 3; ++i) {
        GtkWidget *r = gtk_radio_button_new_with_label(group, names[i]);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(r));
        if (current == timers[i]) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(r), TRUE);
        g_signal_connect(r, "toggled", G_CALLBACK(timer_toggled), GINT_TO_POINTER(timers[i]));
        gtk_box_pack_start(GTK_BOX(box), r, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 6);
    gtk_box_pack_start(GTK_BOX(box), section_title("Options"), FALSE, FALSE, 0);
    static const struct { const char *key, *label; bool fallback; } checks[] = {
        {"show-thumbnail", "Show Floating Thumbnail", true},
        {"copy-to-clipboard", "Copy to Clipboard", true},
        {"show-pointer", "Show Mouse Pointer", false},
        {"record-audio", "Record Microphone", false},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(checks); ++i) {
        if (i == 2 && !shot_is_wayland()) continue;  /* Xorg stills never include the pointer */
        GtkWidget *c = gtk_check_button_new_with_label(checks[i].label);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c), shot_setting_bool(checks[i].key, checks[i].fallback));
        g_signal_connect(c, "toggled", G_CALLBACK(bool_toggled), (gpointer)checks[i].key);
        gtk_box_pack_start(GTK_BOX(box), c, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(box);
    GtkWidget *pop = gtk_popover_new(NULL);
    gtk_container_add(GTK_CONTAINER(pop), box);
    gtk_style_context_add_class(gtk_widget_get_style_context(pop), "fg-shot-options");
    return pop;
}

static void close_clicked(GtkButton *b, gpointer d) { (void)b; (void)d; cancel(); }
static void capture_clicked(GtkButton *b, gpointer d) { (void)b; (void)d; take(); }

static GtkWidget *separator(void) {
    GtkWidget *s = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
    gtk_widget_set_margin_top(s, 6);
    gtk_widget_set_margin_bottom(s, 6);
    gtk_widget_set_margin_start(s, 4);
    gtk_widget_set_margin_end(s, 4);
    return s;
}

static GtkWidget *build_bar(void) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "fg-shot-bar");
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(close, "Close (Esc)");
    gtk_style_context_add_class(gtk_widget_get_style_context(close), "fg-shot-close");
    gtk_widget_set_valign(close, GTK_ALIGN_CENTER);
    g_signal_connect(close, "clicked", G_CALLBACK(close_clicked), NULL);
    gtk_box_pack_start(GTK_BOX(bar), close, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), separator(), FALSE, FALSE, 0);
    GSList *group = NULL;
    memset(ov.mode_buttons, 0, sizeof(ov.mode_buttons));
    gtk_box_pack_start(GTK_BOX(bar), mode_button(&group, SHOT_MODE_SCREEN, "Capture Entire Screen (1)"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), mode_button(&group, SHOT_MODE_WINDOW, "Capture Selected Window (2)"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), mode_button(&group, SHOT_MODE_SELECTION, "Capture Selected Portion (3)"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), separator(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), mode_button(&group, SHOT_MODE_RECORD_SCREEN, "Record Entire Screen (4)"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), mode_button(&group, SHOT_MODE_RECORD_SELECTION, "Record Selected Portion (5)"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), separator(), FALSE, FALSE, 0);
    GtkWidget *options = gtk_menu_button_new();
    GtkWidget *label = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_box_pack_start(GTK_BOX(label), gtk_label_new("Options"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(label), gtk_image_new_from_icon_name("pan-down-symbolic", GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(options), label);
    GtkWidget *pop = options_menu();
    gtk_popover_set_relative_to(GTK_POPOVER(pop), options);
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_TOP);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(options), pop);
    gtk_menu_button_set_direction(GTK_MENU_BUTTON(options), GTK_ARROW_UP);
    gtk_style_context_add_class(gtk_widget_get_style_context(options), "fg-shot-text");
    gtk_widget_set_can_focus(options, FALSE);
    gtk_box_pack_start(GTK_BOX(bar), options, FALSE, FALSE, 0);
    ov.capture_button = gtk_button_new_with_label("Capture");
    gtk_style_context_add_class(gtk_widget_get_style_context(ov.capture_button), "fg-shot-capture");
    gtk_widget_set_can_focus(ov.capture_button, FALSE);
    g_signal_connect(ov.capture_button, "clicked", G_CALLBACK(capture_clicked), NULL);
    gtk_box_pack_start(GTK_BOX(bar), ov.capture_button, FALSE, FALSE, 2);
    GtkWidget *host = gtk_event_box_new();  /* keeps clicks on the bar from starting a selection */
    gtk_container_add(GTK_CONTAINER(host), bar);
    gtk_widget_set_halign(host, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(host, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(host, 96);
    return host;
}

/* ---- Windows ---- */

static void grab_on_map(GtkWidget *w, gpointer data) {
    (void)data;
    if (ov.grabbed || shot_is_wayland()) return;
    GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
    GdkCursor *cursor = gdk_cursor_new_from_name(gtk_widget_get_display(w), "crosshair");
    for (int i = 0; i < 20 && !ov.grabbed; ++i) {
        ov.grabbed = gdk_seat_grab(seat, gtk_widget_get_window(w), GDK_SEAT_CAPABILITY_ALL, TRUE, cursor, NULL, NULL, NULL) ==
                     GDK_GRAB_SUCCESS;
        if (!ov.grabbed) g_usleep(10000);
    }
    if (cursor) g_object_unref(cursor);
    gtk_window_present(GTK_WINDOW(w));
}

static void realized(GtkWidget *area, Surface *s) {
    (void)area;
    set_cursor(s, 0);
}

static Surface *open_surface(ShotScreen *screen, GdkMonitor *monitor, bool with_bar) {
    Surface *s = g_new0(Surface, 1);
    s->screen = screen;
    s->monitor = monitor;
    bool wayland = shot_is_wayland();
    s->window = gtk_window_new(wayland ? GTK_WINDOW_TOPLEVEL : GTK_WINDOW_POPUP);
    gtk_window_set_title(GTK_WINDOW(s->window), "Screenshot");
    gtk_widget_set_app_paintable(s->window, TRUE);
    if (wayland) {
        gtk_layer_init_for_window(GTK_WINDOW(s->window));
        gtk_layer_set_namespace(GTK_WINDOW(s->window), "stillo-screenshot");
        gtk_layer_set_layer(GTK_WINDOW(s->window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        if (monitor) gtk_layer_set_monitor(GTK_WINDOW(s->window), monitor);
        for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; ++edge)
            gtk_layer_set_anchor(GTK_WINDOW(s->window), edge, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(s->window), -1);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(s->window),
                                    with_bar || !ov.bar ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
                                                        : GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
    } else {
        gtk_window_move(GTK_WINDOW(s->window), screen->geo.x, screen->geo.y);
        gtk_window_set_type_hint(GTK_WINDOW(s->window), GDK_WINDOW_TYPE_HINT_DND);
        gtk_window_set_keep_above(GTK_WINDOW(s->window), TRUE);
        g_signal_connect(s->window, "map", G_CALLBACK(grab_on_map), NULL);
    }
    gtk_window_set_default_size(GTK_WINDOW(s->window), screen->geo.width, screen->geo.height);
    gtk_widget_set_size_request(s->window, screen->geo.width, screen->geo.height);
    GtkWidget *stack = gtk_overlay_new();
    s->area = gtk_drawing_area_new();
    gtk_widget_add_events(s->area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK);
    g_signal_connect(s->area, "draw", G_CALLBACK(draw), s);
    g_signal_connect(s->area, "motion-notify-event", G_CALLBACK(motion), s);
    g_signal_connect(s->area, "button-press-event", G_CALLBACK(press), s);
    g_signal_connect(s->area, "button-release-event", G_CALLBACK(release), s);
    g_signal_connect_after(s->area, "realize", G_CALLBACK(realized), s);
    g_signal_connect(s->window, "key-press-event", G_CALLBACK(key), NULL);
    gtk_container_add(GTK_CONTAINER(stack), s->area);
    if (with_bar) gtk_overlay_add_overlay(GTK_OVERLAY(stack), build_bar());
    gtk_container_add(GTK_CONTAINER(s->window), stack);
    gtk_widget_show_all(s->window);
    return s;
}

void shot_overlay_open(ShotCapture *c, ShotMode mode, bool bar, ShotChosen done, gpointer data) {
    if (ov.open) shot_overlay_close();
    ov.open = true;
    ov.bar = bar;
    ov.capture = c;
    ov.mode = mode;
    ov.done = done;
    ov.data = data;
    ov.dragging = false;
    ov.sel = (GdkRectangle){0};
    if (bar && shot_settings()) {
        int x, y, w, h;
        g_settings_get(shot_settings(), "selection", "(iiii)", &x, &y, &w, &h);
        ov.sel = (GdkRectangle){x, y, w, h};
        clamp_selection(&ov.sel);
        if (ov.sel.width < MIN_SELECTION || ov.sel.height < MIN_SELECTION) ov.sel = (GdkRectangle){0};
    }
    ShotScreen *first = c->screens->pdata[0];
    ov.px = c->pointer_known ? c->pointer_x : first->geo.x + first->geo.width / 2.;
    ov.py = c->pointer_known ? c->pointer_y : first->geo.y + first->geo.height / 2.;
    ShotScreen *home = shot_capture_screen_at(c, (int)ov.px, (int)ov.py);
    ov.surfaces = g_ptr_array_new();
    GdkDisplay *display = gdk_display_get_default();
    /* Open the pointer's display last, so that on Xorg it holds the grab and stays on top. */
    for (int pass = 0; pass < 2; ++pass)
        for (guint i = 0; i < c->screens->len; ++i) {
            ShotScreen *s = c->screens->pdata[i];
            if ((s == home) != (pass == 1)) continue;
            GdkMonitor *m = (int)i < gdk_display_get_n_monitors(display) ? gdk_display_get_monitor(display, (int)i) : NULL;
            g_ptr_array_add(ov.surfaces, open_surface(s, m, bar && s == home));
        }
    if (bar) set_mode(mode);
    update_capture_button();
}
