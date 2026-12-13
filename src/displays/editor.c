#define _POSIX_C_SOURCE 200809L
#include "display.h"
#include "editor.h"
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    GtkWidget *root, *monitor, *modes, *rotation, *enabled, *x, *y, *scale, *map, *status, *apply;
    GtkWidget *name, *model;
    GtkWidget *mirror, *primary, *dialog;
    DisplayState *state;
    char **baseline;
    char *connected;
    gboolean wayland, loading, dragging, moved, settling, applying, unplugged, orphaned;
    double zoom, left, top, start_x, start_y, show_x, show_y, land_x, land_y;
    int original_x, original_y, drag;
    gint64 settle_start;
    GArray *from, *to; /* screen boxes the map eases between */
    guint hotplug, settle_tick;
} Editor;

gboolean display_wayland_session(void) {
    const char *type = g_getenv("XDG_SESSION_TYPE");
    return type ? g_str_equal(type, "wayland") : g_getenv("WAYLAND_DISPLAY") != NULL;
}

static DisplayHead *current(Editor *e) {
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(e->monitor));
    return e->state && i >= 0 && i < (int)e->state->heads->len ? e->state->heads->pdata[i] : NULL;
}

static const double scales[] = {1, 1.25, 1.5, 1.75, 2, 2.5, 3};

/* Selects the menu entry for a scale, adding one for a value set elsewhere (such as 1.2). */
static void set_scale(GtkWidget *combo, double value) {
    if (value <= 0)
        value = 1;
    char id[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_dtostr(id, sizeof id, value);
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), id)) {
        g_autofree char *name = g_strdup_printf("%g%%", value * 100);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), id, name);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), id);
    }
}

static void status(Editor *e, const char *message) {
    gtk_label_set_text(GTK_LABEL(e->status), message);
    gtk_widget_set_visible(e->status, message && *message);
}

static void sync_mirror(Editor *e) {
    g_autoptr(GArray) sizes = display_common_sizes(e->state);
    gboolean possible = e->state->heads->len > 1 && sizes->len > 0;
    gtk_widget_set_sensitive(e->mirror, possible);
    gtk_widget_set_tooltip_text(
        e->mirror, possible ? "Show the same picture on every connected display."
                 : e->state->heads->len > 1
                     ? "The connected displays share no resolution, so they cannot be mirrored."
                     : "Connect a second display to mirror.");
    gtk_switch_set_active(GTK_SWITCH(e->mirror), display_is_mirrored(e->state));
}

static void choose(GtkComboBox *combo, gpointer data) {
    (void)combo; /* NULL when called directly */
    Editor *e = data;
    DisplayHead *h = current(e);
    if (!h || e->loading)
        return;
    e->loading = TRUE;
    g_autofree char *title = g_strdup_printf("%d  ·  %s", gtk_combo_box_get_active(GTK_COMBO_BOX(e->monitor)) + 1, h->name);
    gtk_label_set_text(GTK_LABEL(e->name), title);
    gtk_label_set_text(GTK_LABEL(e->model), h->description && *h->description ? h->description
                                                                            : "Unknown monitor");
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(e->modes));
    for (guint i = 0; i < h->modes->len; ++i) {
        DisplayMode *mode = h->modes->pdata[i];
        g_autofree char *name =
            mode->refresh > 0
                ? g_strdup_printf("%d × %d  ·  %.0f Hz%s", mode->width, mode->height,
                                  mode->refresh, mode->preferred ? "  (recommended)" : "")
                : g_strdup_printf("%d × %d", mode->width, mode->height);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(e->modes), name);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(e->modes), h->current >= 0 ? h->current : 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(e->rotation), h->rotation);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->x), h->x);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->y), h->y);
    set_scale(e->scale, e->wayland ? h->scale : display_interface_scale());
    gtk_switch_set_active(GTK_SWITCH(e->enabled), h->enabled);
    gtk_switch_set_active(GTK_SWITCH(e->primary), h->primary);
    gtk_widget_set_sensitive(e->primary, h->enabled);
    sync_mirror(e);
    gboolean mirrored = display_is_mirrored(e->state);
    gtk_widget_set_sensitive(e->x, !mirrored);
    gtk_widget_set_sensitive(e->y, !mirrored);
    gtk_widget_set_sensitive(e->rotation, !mirrored);
    gtk_widget_set_sensitive(e->scale, e->wayland ? !mirrored : display_interface_scale() > 0);
    e->loading = FALSE;
    gtk_widget_queue_draw(e->map);
}

/* Xorg: one scale for the whole session, applied at once by the shell's XSETTINGS. */
static void interface_scale(GtkComboBox *combo, gpointer data) {
    Editor *e = data;
    const char *id = gtk_combo_box_get_active_id(combo);
    if (e->loading || !id)
        return;
    display_set_interface_scale(g_ascii_strtod(id, NULL));
    status(e, "Scale changed for all displays. Open apps update right away; some older apps "
              "update after they restart.");
}

static void staged(Editor *e) {
    gtk_widget_set_sensitive(e->apply, TRUE);
    status(e, "");
    gtk_widget_queue_draw(e->map);
}

static void stage(GtkWidget *widget, gpointer data) {
    Editor *e = data;
    DisplayHead *h = current(e);
    if (!h || e->loading)
        return;
    gboolean mirrored = display_is_mirrored(e->state);
    h->enabled = gtk_switch_get_active(GTK_SWITCH(e->enabled));
    h->current = gtk_combo_box_get_active(GTK_COMBO_BOX(e->modes));
    h->rotation = gtk_combo_box_get_active(GTK_COMBO_BOX(e->rotation));
    h->x = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(e->x));
    h->y = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(e->y));
    if (e->wayland)
        h->scale = g_ascii_strtod(gtk_combo_box_get_active_id(GTK_COMBO_BOX(e->scale)), NULL);
    if (mirrored && widget == e->modes && h->current >= 0) {
        /* Keep every mirrored display on the size chosen here, when they all offer it. */
        DisplayMode *m = h->modes->pdata[h->current];
        if (!display_mirror(e->state, m->width, m->height))
            display_extend(e->state);
    }
    if (!h->enabled)
        h->primary = FALSE;
    staged(e);
    if (widget == e->modes || widget == e->enabled)
        choose(NULL, e);
}

static void toggled(GObject *w, GParamSpec *spec, gpointer data) {
    (void)spec;
    stage(GTK_WIDGET(w), data);
}

static void mirror_toggled(GObject *w, GParamSpec *spec, gpointer data) {
    (void)w;
    (void)spec;
    Editor *e = data;
    if (e->loading || !e->state)
        return;
    gboolean on = gtk_switch_get_active(GTK_SWITCH(e->mirror));
    if (on == display_is_mirrored(e->state))
        return;
    if (on) {
        int width, height;
        if (!display_mirror_size(e->state, &width, &height) ||
            !display_mirror(e->state, width, height)) {
            status(e, "These displays cannot be mirrored.");
            choose(NULL, e);
            return;
        }
    } else {
        display_extend(e->state);
    }
    staged(e);
    choose(NULL, e);
}

static void primary_toggled(GObject *w, GParamSpec *spec, gpointer data) {
    (void)w;
    (void)spec;
    Editor *e = data;
    DisplayHead *h = current(e);
    if (e->loading || !h)
        return;
    gboolean on = gtk_switch_get_active(GTK_SWITCH(e->primary));
    for (guint i = 0; i < e->state->heads->len; ++i) {
        DisplayHead *o = e->state->heads->pdata[i];
        o->primary = on && o == h;
    }
    staged(e);
}

static void reload(Editor *e) {
    g_autoptr(GError) err = NULL;
    DisplayState *state = display_read(e->wayland, &err);
    if (!state) {
        status(e, err->message);
        return;
    }
    e->loading = TRUE;
    int selected = gtk_combo_box_get_active(GTK_COMBO_BOX(e->monitor));
    display_free(e->state);
    e->state = state;
    g_strfreev(e->baseline);
    e->baseline = display_command(state, NULL);
    g_free(e->connected);
    e->connected = display_connected(state);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(e->monitor));
    for (guint i = 0; i < state->heads->len; ++i) {
        DisplayHead *h = state->heads->pdata[i];
        g_autofree char *label = g_strdup_printf("%u  ·  %s", i + 1, h->name);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(e->monitor), label);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(e->monitor),
                             CLAMP(selected, 0, (int)state->heads->len - 1));
    e->loading = FALSE;
    choose(NULL, e);
    gtk_widget_set_sensitive(e->apply, FALSE);
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static PangoLayout *text(GtkWidget *widget, const char *s, double points, gboolean bold) {
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, s);
    PangoFontDescription *font = pango_font_description_copy(pango_context_get_font_description(
        pango_layout_get_context(layout)));
    pango_font_description_set_size(font, (int)(points * PANGO_SCALE));
    pango_font_description_set_weight(font, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    return layout;
}

/* The map: each enabled display as a small screen, the selected one in the accent colour and
 * the preferred one with a top bar, as it appears on the desk.
 *
 * Dragging: the screen follows the pointer exactly, lifted, while the map keeps its scale. It is
 * pulled onto the nearest place where it touches a neighbour edge to edge without overlapping,
 * lining up with neighbours' tops, bottoms, sides and centres; guides show each alignment. On
 * release it settles there and the map eases to its new framing. */

typedef struct {
    double x, y, w, h;
} Box;

#define SETTLE_US 220000
#define PULL_PX 26.   /* how close, on screen, the pointer must be for the screen to jump into place */
#define ALIGN_PX 9.   /* how close an edge or centre must be to line up with a neighbour's */

static gboolean head_shown(Editor *e, guint i) {
    DisplayHead *h = e->state->heads->pdata[i];
    return h->enabled;
}

static void head_box(Editor *e, guint i, double x, double y, Box *b) {
    int w, h;
    display_head_size(e->state->heads->pdata[i], &w, &h);
    *b = (Box){x, y, w, h};
}

static void frame_view(Editor *e, int w, int t, double *zoom, double *left, double *top) {
    int xmin = G_MAXINT, ymin = G_MAXINT, xmax = G_MININT, ymax = G_MININT, wide = 1, tall = 1;
    for (guint i = 0; i < e->state->heads->len; ++i) {
        DisplayHead *h = e->state->heads->pdata[i];
        int hw, ht;
        display_head_size(h, &hw, &ht);
        if (!h->enabled)
            continue;
        wide = MAX(wide, hw);
        tall = MAX(tall, ht);
        xmin = MIN(xmin, h->x);
        ymin = MIN(ymin, h->y);
        xmax = MAX(xmax, h->x + hw);
        ymax = MAX(ymax, h->y + ht);
    }
    if (xmin > xmax) {
        *zoom = 0;
        return;
    }
    /* Room around the screens for about a third of a display on every side, so one can be dragged
     * beside, above or below the others and its landing place still be seen. */
    *zoom = MIN((w - 40.) / (xmax - xmin + wide * 0.7), (t - 30.) / (ymax - ymin + tall * 0.7));
    *zoom = MAX(*zoom, 0.005);
    *left = (w - (xmax - xmin) * *zoom) / 2. - xmin * *zoom;
    *top = (t - (ymax - ymin) * *zoom) / 2. - ymin * *zoom;
}

static gboolean overlaps(const Box *a, const Box *b) {
    return a->x < b->x + b->w - 0.5 && b->x < a->x + a->w - 0.5 && a->y < b->y + b->h - 0.5 &&
           b->y < a->y + a->h - 0.5;
}

static gboolean touches(const Box *a, const Box *b) {
    gboolean side = (fabs(a->x + a->w - b->x) < 0.5 || fabs(b->x + b->w - a->x) < 0.5) &&
                    MIN(a->y + a->h, b->y + b->h) - MAX(a->y, b->y) > 0.5;
    gboolean stack = (fabs(a->y + a->h - b->y) < 0.5 || fabs(b->y + b->h - a->y) < 0.5) &&
                     MIN(a->x + a->w, b->x + b->w) - MAX(a->x, b->x) > 0.5;
    return side || stack;
}

/* Every enabled display, with the dragged one at (x, y), forms one block with no overlaps. */
static gboolean arrangement_valid(Editor *e, guint drag, double x, double y) {
    guint n = e->state->heads->len, count = 0;
    Box boxes[n];
    guint ids[n];
    for (guint i = 0; i < n; ++i) {
        if (!head_shown(e, i))
            continue;
        DisplayHead *h = e->state->heads->pdata[i];
        head_box(e, i, i == drag ? x : h->x, i == drag ? y : h->y, &boxes[count]);
        ids[count++] = i;
    }
    for (guint a = 0; a < count; ++a)
        if (ids[a] == drag)
            for (guint b = 0; b < count; ++b)
                if (b != a && overlaps(&boxes[a], &boxes[b]))
                    return FALSE;
    gboolean reached[n];
    memset(reached, 0, sizeof reached);
    guint stack[n], depth = 0, seen = 0;
    if (!count)
        return TRUE;
    reached[0] = TRUE;
    stack[depth++] = 0;
    while (depth) {
        guint a = stack[--depth];
        ++seen;
        for (guint b = 0; b < count; ++b)
            if (!reached[b] && touches(&boxes[a], &boxes[b])) {
                reached[b] = TRUE;
                stack[depth++] = b;
            }
    }
    return seen == count;
}

/* Lines a free coordinate up with a neighbour's start, end or centre, when one is close. */
static double align(double v, double size, double start, double length, double reach) {
    double targets[] = {start, start + length - size, start + (length - size) / 2};
    double best = v, gap = reach;
    for (guint k = 0; k < 3; ++k)
        if (fabs(v - targets[k]) < gap) {
            gap = fabs(v - targets[k]);
            best = targets[k];
        }
    return best;
}

/* The nearest place to (rx, ry) for display drag that keeps every display connected without
 * overlaps: flush against a neighbour's side, lined up with it when close. */
static gboolean settle_point(Editor *e, guint drag, double rx, double ry, double zoom, double *sx, double *sy) {
    Box me;
    head_box(e, drag, rx, ry, &me);
    double reach = ALIGN_PX / MAX(zoom, 0.001), best = G_MAXDOUBLE;
    gboolean found = FALSE;
    for (guint i = 0; i < e->state->heads->len; ++i) {
        if (i == drag || !head_shown(e, i))
            continue;
        DisplayHead *o = e->state->heads->pdata[i];
        Box b;
        head_box(e, i, o->x, o->y, &b);
        /* Share at least a quarter of the shorter edge, so the screens stay clearly joined
         * (a pointer can cross between them) rather than meeting at a corner. */
        double my = MIN(me.h, b.h) / 4., mx = MIN(me.w, b.w) / 4.;
        double cand[4][2];
        double y = CLAMP(ry, b.y - me.h + my, b.y + b.h - my);
        double x = CLAMP(rx, b.x - me.w + mx, b.x + b.w - mx);
        y = align(y, me.h, b.y, b.h, reach);
        x = align(x, me.w, b.x, b.w, reach);
        cand[0][0] = b.x + b.w, cand[0][1] = y;  /* right of it */
        cand[1][0] = b.x - me.w, cand[1][1] = y; /* left of it */
        cand[2][0] = x, cand[2][1] = b.y + b.h;  /* below it */
        cand[3][0] = x, cand[3][1] = b.y - me.h; /* above it */
        for (guint k = 0; k < 4; ++k) {
            double cx = round(cand[k][0]), cy = round(cand[k][1]);
            double d = hypot(cx - rx, cy - ry);
            if (d < best && arrangement_valid(e, drag, cx, cy)) {
                best = d;
                *sx = cx;
                *sy = cy;
                found = TRUE;
            }
        }
    }
    return found;
}

static double ease(double t) {
    t = CLAMP(t, 0, 1);
    return 1 - pow(1 - t, 3);
}

/* Where display i is drawn right now, on screen. */
static void screen_box(Editor *e, guint i, Box *out) {
    if (e->settling && e->from && i < e->from->len) {
        double t = ease((g_get_monotonic_time() - e->settle_start) / (double)SETTLE_US);
        Box a = g_array_index(e->from, Box, i), b = g_array_index(e->to, Box, i);
        *out = (Box){a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.w + (b.w - a.w) * t, a.h + (b.h - a.h) * t};
        return;
    }
    DisplayHead *h = e->state->heads->pdata[i];
    double x = h->x, y = h->y;
    if (e->dragging && (int)i == e->drag) {
        x = e->show_x;
        y = e->show_y;
    }
    Box b;
    head_box(e, i, x, y, &b);
    *out = (Box){e->left + b.x * e->zoom, e->top + b.y * e->zoom, b.w * e->zoom, b.h * e->zoom};
}

static void draw_head(Editor *e, GtkWidget *widget, cairo_t *cr, guint i, Box s, gboolean selected,
                      gboolean lifted, const GdkRGBA *fg, const GdkRGBA *accent) {
    DisplayHead *h = e->state->heads->pdata[i];
    gboolean mirrored = display_is_mirrored(e->state);
    double x = s.x + 3, y = s.y + 3, sw = MAX(8., s.w - 6), sh = MAX(8., s.h - 6);
    if (lifted) {
        /* Picked up: a deeper, softer shadow. */
        for (int k = 6; k >= 1; --k) {
            rounded(cr, x - k * 0.6, y + 4 + k * 1.2, sw + k * 1.2, sh + k * 0.8, 11 + k);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.045);
            cairo_fill(cr);
        }
    } else {
        rounded(cr, x, y + 2, sw, sh, 9);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
        cairo_fill(cr);
    }
    rounded(cr, x, y, sw, sh, 9);
    if (selected) {
        cairo_pattern_t *fill = cairo_pattern_create_linear(0, y, 0, y + sh);
        cairo_pattern_add_color_stop_rgb(fill, 0, MIN(1, accent->red + 0.10), MIN(1, accent->green + 0.10),
                                         MIN(1, accent->blue + 0.06));
        cairo_pattern_add_color_stop_rgb(fill, 1, accent->red * 0.82, accent->green * 0.82, accent->blue * 0.88);
        cairo_set_source(cr, fill);
        cairo_fill_preserve(cr);
        cairo_pattern_destroy(fill);
        cairo_set_source_rgba(cr, 1, 1, 1, lifted ? 0.75 : 0.55);
    } else {
        cairo_set_source_rgba(cr, fg->red, fg->green, fg->blue, 0.13);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, fg->red, fg->green, fg->blue, 0.22);
    }
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    if (selected && gtk_widget_has_focus(widget) && !lifted) {
        rounded(cr, x - 3.5, y - 3.5, sw + 7, sh + 7, 12);
        cairo_set_source_rgba(cr, accent->red, accent->green, accent->blue, 0.6);
        cairo_set_line_width(cr, 2);
        cairo_stroke(cr);
    }
    if (h->primary && sh > 30) {
        /* The top bar lives on the preferred display. */
        cairo_save(cr);
        rounded(cr, x, y, sw, sh, 9);
        cairo_clip(cr);
        cairo_rectangle(cr, x, y, sw, MAX(5., sh * 0.07));
        cairo_set_source_rgba(cr, selected ? 1 : fg->red, selected ? 1 : fg->green, selected ? 1 : fg->blue,
                              selected ? 0.32 : 0.20);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    GdkRGBA on = selected ? (GdkRGBA){1, 1, 1, 1} : *fg;
    GString *numbers = g_string_new(NULL);
    for (guint k = 0; k < e->state->heads->len; ++k)
        if (mirrored ? ((DisplayHead *)e->state->heads->pdata[k])->enabled : k == i)
            g_string_append_printf(numbers, "%s%u", numbers->len ? " = " : "", k + 1);
    g_autofree char *number = g_string_free(numbers, FALSE);
    PangoLayout *big = text(widget, number, MIN(26., MAX(11., sh * 0.22)), TRUE);
    g_autofree char *caption = mirrored ? g_strdup("Mirrored")
                               : h->primary ? g_strdup_printf("%s  ★", h->name) : g_strdup(h->name);
    PangoLayout *small = text(widget, caption, 9, FALSE);
    int bw, bh, cw, ch;
    pango_layout_get_pixel_size(big, &bw, &bh);
    pango_layout_get_pixel_size(small, &cw, &ch);
    double total = bh + (sh > bh + ch + 8 ? ch + 2 : 0);
    double ty = y + (sh - total) / 2;
    cairo_set_source_rgba(cr, on.red, on.green, on.blue, 0.95);
    cairo_move_to(cr, x + (sw - bw) / 2, ty);
    pango_cairo_show_layout(cr, big);
    if (sh > bh + ch + 8 && sw > cw + 8) {
        cairo_set_source_rgba(cr, on.red, on.green, on.blue, 0.78);
        cairo_move_to(cr, x + (sw - cw) / 2, ty + bh + 2);
        pango_cairo_show_layout(cr, small);
    }
    g_object_unref(big);
    g_object_unref(small);
}

/* Guides for each edge or centre of the dragged screen that lines up with a neighbour. */
static void draw_guides(Editor *e, cairo_t *cr, int w, int t, const GdkRGBA *accent) {
    Box me;
    head_box(e, e->drag, e->show_x, e->show_y, &me);
    double mine_x[] = {me.x, me.x + me.w, me.x + me.w / 2}, mine_y[] = {me.y, me.y + me.h, me.y + me.h / 2};
    cairo_save(cr);
    cairo_set_source_rgba(cr, accent->red, accent->green, accent->blue, 0.85);
    cairo_set_line_width(cr, 1);
    double dash[] = {4, 3};
    cairo_set_dash(cr, dash, 2, 0);
    for (guint i = 0; i < e->state->heads->len; ++i) {
        if ((int)i == e->drag || !head_shown(e, i))
            continue;
        DisplayHead *o = e->state->heads->pdata[i];
        Box b;
        head_box(e, i, o->x, o->y, &b);
        double theirs_x[] = {b.x, b.x + b.w, b.x + b.w / 2}, theirs_y[] = {b.y, b.y + b.h, b.y + b.h / 2};
        for (guint a = 0; a < 3; ++a)
            for (guint c = 0; c < 3; ++c) {
                /* A shared side where two screens meet is not an alignment worth showing. */
                if ((a == 2) != (c == 2))
                    continue;
                if (fabs(mine_x[a] - theirs_x[c]) < 0.5 && !(a != c && a < 2 && touches(&me, &b))) {
                    double sx = round(e->left + mine_x[a] * e->zoom) + 0.5;
                    cairo_move_to(cr, sx, 0);
                    cairo_line_to(cr, sx, t);
                }
                if (fabs(mine_y[a] - theirs_y[c]) < 0.5 && !(a != c && a < 2 && touches(&me, &b))) {
                    double sy = round(e->top + mine_y[a] * e->zoom) + 0.5;
                    cairo_move_to(cr, 0, sy);
                    cairo_line_to(cr, w, sy);
                }
            }
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

static gboolean draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Editor *e = data;
    if (!e->state)
        return FALSE;
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    int w = gtk_widget_get_allocated_width(widget), t = gtk_widget_get_allocated_height(widget);
    gtk_render_background(style, cr, 0, 0, w, t);
    GdkRGBA fg, accent;
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &fg);
    if (!gtk_style_context_lookup_color(style, "theme_selected_bg_color", &accent))
        gdk_rgba_parse(&accent, "#0a84ff");
    /* The map keeps its framing while a screen is held or settling. */
    if (!e->dragging && !e->settling) {
        frame_view(e, w, t, &e->zoom, &e->left, &e->top);
        if (e->zoom <= 0)
            return FALSE;
    }
    gboolean mirrored = display_is_mirrored(e->state);
    if (e->dragging && e->moved) {
        /* Where the held screen will land when let go. */
        Box land;
        head_box(e, e->drag, e->land_x, e->land_y, &land);
        if (fabs(e->land_x - e->show_x) + fabs(e->land_y - e->show_y) > 0.5) {
            rounded(cr, e->left + land.x * e->zoom + 3, e->top + land.y * e->zoom + 3, MAX(8., land.w * e->zoom - 6),
                    MAX(8., land.h * e->zoom - 6), 9);
            cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.14);
            cairo_fill_preserve(cr);
            double dash[] = {5, 4};
            cairo_set_dash(cr, dash, 2, 0);
            cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.8);
            cairo_set_line_width(cr, 1.5);
            cairo_stroke(cr);
            cairo_set_dash(cr, NULL, 0, 0);
        }
    }
    for (guint i = 0; i < e->state->heads->len; ++i) {
        if (!head_shown(e, i) || (e->dragging && e->moved && (int)i == e->drag))
            continue;
        Box s;
        screen_box(e, i, &s);
        draw_head(e, widget, cr, i, s, current(e) == e->state->heads->pdata[i] && !mirrored, FALSE, &fg, &accent);
        if (mirrored)
            break; /* every head shows the same picture: draw it once */
    }
    if (e->dragging && e->moved) {
        draw_guides(e, cr, w, t, &accent);
        Box s;
        screen_box(e, e->drag, &s);
        draw_head(e, widget, cr, e->drag, s, TRUE, TRUE, &fg, &accent);
    }
    return FALSE;
}

static int head_at(Editor *e, double px, double py) {
    for (guint i = 0; i < e->state->heads->len; ++i) {
        if (!head_shown(e, i))
            continue;
        Box s;
        screen_box(e, i, &s);
        if (px >= s.x && py >= s.y && px <= s.x + s.w && py <= s.y + s.h)
            return (int)i;
    }
    return -1;
}

static gboolean settle_tick(GtkWidget *w, GdkFrameClock *clock, gpointer data) {
    (void)clock;
    Editor *e = data;
    gtk_widget_queue_draw(w);
    if (g_get_monotonic_time() - e->settle_start < SETTLE_US)
        return G_SOURCE_CONTINUE;
    e->settling = FALSE;
    e->settle_tick = 0;
    g_clear_pointer(&e->from, g_array_unref);
    g_clear_pointer(&e->to, g_array_unref);
    return G_SOURCE_REMOVE;
}

/* Moves display i to (x, y) for good, and eases every screen and the framing there. */
static void place(Editor *e, guint i, double x, double y) {
    guint n = e->state->heads->len;
    GArray *from = g_array_sized_new(FALSE, FALSE, sizeof(Box), n);
    for (guint k = 0; k < n; ++k) {
        Box s;
        screen_box(e, k, &s);
        g_array_append_val(from, s);
    }
    DisplayHead *h = e->state->heads->pdata[i];
    h->x = (int)x;
    h->y = (int)y;
    /* Keep the desktop's top-left corner at 0,0. */
    int xmin = G_MAXINT, ymin = G_MAXINT;
    for (guint k = 0; k < n; ++k)
        if (head_shown(e, k)) {
            DisplayHead *o = e->state->heads->pdata[k];
            xmin = MIN(xmin, o->x);
            ymin = MIN(ymin, o->y);
        }
    for (guint k = 0; xmin != G_MAXINT && k < n; ++k) {
        DisplayHead *o = e->state->heads->pdata[k];
        if (o->enabled) {
            o->x -= xmin;
            o->y -= ymin;
        }
    }
    e->dragging = FALSE;
    frame_view(e, gtk_widget_get_allocated_width(e->map), gtk_widget_get_allocated_height(e->map), &e->zoom,
               &e->left, &e->top);
    GArray *to = g_array_sized_new(FALSE, FALSE, sizeof(Box), n);
    e->settling = FALSE;
    for (guint k = 0; k < n; ++k) {
        Box s;
        screen_box(e, k, &s);
        g_array_append_val(to, s);
    }
    g_clear_pointer(&e->from, g_array_unref);
    g_clear_pointer(&e->to, g_array_unref);
    e->from = from;
    e->to = to;
    e->settling = TRUE;
    e->settle_start = g_get_monotonic_time();
    if (!e->settle_tick)
        e->settle_tick = gtk_widget_add_tick_callback(e->map, settle_tick, e, NULL);
    /* Show the new position in the rows below without staging it twice. */
    if (current(e) == h) {
        e->loading = TRUE;
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->x), h->x);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(e->y), h->y);
        e->loading = FALSE;
    }
    staged(e);
}

static void set_cursor(GtkWidget *w, const char *name) {
    GdkWindow *window = gtk_widget_get_window(w);
    if (!window)
        return;
    GdkCursor *cursor = name ? gdk_cursor_new_from_name(gtk_widget_get_display(w), name) : NULL;
    gdk_window_set_cursor(window, cursor);
    if (cursor)
        g_object_unref(cursor);
}

static gboolean movable(Editor *e) {
    guint shown = 0;
    for (guint i = 0; i < e->state->heads->len; ++i)
        shown += head_shown(e, i);
    return shown > 1 && !display_is_mirrored(e->state);
}

static gboolean press(GtkWidget *w, GdkEventButton *event, gpointer data) {
    Editor *e = data;
    if (!e->state || event->button != 1 || event->type != GDK_BUTTON_PRESS)
        return FALSE;
    gtk_widget_grab_focus(w);
    int i = head_at(e, event->x, event->y);
    if (i < 0)
        return TRUE;
    gtk_combo_box_set_active(GTK_COMBO_BOX(e->monitor), i);
    if (!movable(e))
        return TRUE;
    if (e->settling) {
        /* Catch a settling screen where it is now. */
        e->settling = FALSE;
        if (e->settle_tick)
            gtk_widget_remove_tick_callback(w, e->settle_tick);
        e->settle_tick = 0;
        g_clear_pointer(&e->from, g_array_unref);
        g_clear_pointer(&e->to, g_array_unref);
        frame_view(e, gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w), &e->zoom, &e->left,
                   &e->top);
    }
    DisplayHead *h = e->state->heads->pdata[i];
    e->dragging = TRUE;
    e->moved = FALSE;
    e->drag = i;
    e->start_x = event->x;
    e->start_y = event->y;
    e->original_x = h->x;
    e->original_y = h->y;
    e->show_x = e->land_x = h->x;
    e->show_y = e->land_y = h->y;
    gtk_widget_queue_draw(w);
    return TRUE;
}

static gboolean drop(Editor *e, GtkWidget *w, double px, double py);

static gboolean motion(GtkWidget *w, GdkEventMotion *event, gpointer data) {
    Editor *e = data;
    if (!e->state)
        return FALSE;
    if (!e->dragging) {
        set_cursor(w, movable(e) && head_at(e, event->x, event->y) >= 0 ? "grab" : NULL);
        return FALSE;
    }
    if (!(event->state & GDK_BUTTON1_MASK))
        return drop(e, w, event->x, event->y); /* the release went elsewhere: drop it here */
    double dx = event->x - e->start_x, dy = event->y - e->start_y;
    if (!e->moved && fabs(dx) + fabs(dy) < 4)
        return TRUE;
    if (!e->moved)
        set_cursor(w, "grabbing");
    e->moved = TRUE;
    double rx = e->original_x + dx / e->zoom, ry = e->original_y + dy / e->zoom;
    /* Keep at least half of the held screen inside the map. */
    Box me;
    head_box(e, e->drag, 0, 0, &me);
    int mw = gtk_widget_get_allocated_width(w), mh = gtk_widget_get_allocated_height(w);
    rx = CLAMP(rx, (4 - e->left) / e->zoom - me.w / 2, (mw - 4 - e->left) / e->zoom - me.w / 2);
    ry = CLAMP(ry, (4 - e->top) / e->zoom - me.h / 2, (mh - 4 - e->top) / e->zoom - me.h / 2);
    if (!settle_point(e, e->drag, rx, ry, e->zoom, &e->land_x, &e->land_y)) {
        e->land_x = e->original_x;
        e->land_y = e->original_y;
    }
    /* Follow the pointer; jump into place once it is close enough. */
    if (hypot(e->land_x - rx, e->land_y - ry) * e->zoom < PULL_PX) {
        e->show_x = e->land_x;
        e->show_y = e->land_y;
    } else {
        e->show_x = rx;
        e->show_y = ry;
    }
    gtk_widget_queue_draw(w);
    return TRUE;
}

static gboolean release(GtkWidget *w, GdkEventButton *event, gpointer data) {
    Editor *e = data;
    if (!e->dragging || event->button != 1)
        return FALSE;
    return drop(e, w, event->x, event->y);
}

static gboolean drop(Editor *e, GtkWidget *w, double px, double py) {
    set_cursor(w, head_at(e, px, py) >= 0 ? "grab" : NULL);
    if (!e->moved) {
        e->dragging = FALSE;
        gtk_widget_queue_draw(w);
        return TRUE;
    }
    if (fabs(e->land_x - e->original_x) < 0.5 && fabs(e->land_y - e->original_y) < 0.5) {
        /* Back where it came from: ease home without staging anything. */
        guint n = e->state->heads->len;
        GArray *from = g_array_sized_new(FALSE, FALSE, sizeof(Box), n), *to = g_array_sized_new(FALSE, FALSE, sizeof(Box), n);
        for (guint k = 0; k < n; ++k) {
            Box s;
            screen_box(e, k, &s);
            g_array_append_val(from, s);
        }
        e->dragging = FALSE;
        for (guint k = 0; k < n; ++k) {
            Box s;
            screen_box(e, k, &s);
            g_array_append_val(to, s);
        }
        g_clear_pointer(&e->from, g_array_unref);
        g_clear_pointer(&e->to, g_array_unref);
        e->from = from;
        e->to = to;
        e->settling = TRUE;
        e->settle_start = g_get_monotonic_time();
        if (!e->settle_tick)
            e->settle_tick = gtk_widget_add_tick_callback(w, settle_tick, e, NULL);
        return TRUE;
    }
    place(e, e->drag, e->land_x, e->land_y);
    return TRUE;
}

static gboolean refocus(GtkWidget *w, GdkEvent *event, gpointer data) {
    (void)event, (void)data;
    gtk_widget_queue_draw(w);
    return FALSE;
}

/* Arrow keys nudge the selected display along its neighbours; Shift moves it further. */
static gboolean key(GtkWidget *w, GdkEventKey *event, gpointer data) {
    (void)w;
    Editor *e = data;
    DisplayHead *h = current(e);
    if (!e->state || !h || !h->enabled || !movable(e) || e->dragging)
        return FALSE;
    int dx = 0, dy = 0;
    switch (event->keyval) {
    case GDK_KEY_Left: case GDK_KEY_KP_Left: dx = -1; break;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: dx = 1; break;
    case GDK_KEY_Up: case GDK_KEY_KP_Up: dy = -1; break;
    case GDK_KEY_Down: case GDK_KEY_KP_Down: dy = 1; break;
    default: return FALSE;
    }
    guint i = (guint)gtk_combo_box_get_active(GTK_COMBO_BOX(e->monitor));
    int w0, h0;
    display_head_size(h, &w0, &h0);
    double step = (event->state & GDK_SHIFT_MASK) ? 100 : 10;
    if (e->settling) {
        /* Finish the last nudge first so steps add up. */
        e->settling = FALSE;
        if (e->settle_tick)
            gtk_widget_remove_tick_callback(e->map, e->settle_tick);
        e->settle_tick = 0;
    }
    /* Slide along the neighbours in the arrow's direction only, lining up with an edge or centre
     * within half a step; at the end of a shared edge the display stops (a drag moves it round). */
    for (double d = step; d <= MAX(w0, h0) + step; d += step) {
        double sx, sy, rx = h->x + dx * d, ry = h->y + dy * d;
        if (settle_point(e, i, rx, ry, ALIGN_PX / (step * 0.6), &sx, &sy) &&
            (dx ? (sx - h->x) * dx >= 1 && fabs(sy - h->y) < 1 : (sy - h->y) * dy >= 1 && fabs(sx - h->x) < 1)) {
            place(e, i, sx, sy);
            return TRUE;
        }
    }
    gtk_widget_error_bell(e->map);
    return TRUE;
}

/* Identification: a large number on every physical display for a few seconds. */
static gboolean close_identify(gpointer data) {
    g_ptr_array_unref(data);
    return G_SOURCE_REMOVE;
}

static void destroy_window(gpointer data) { gtk_widget_destroy(data); }

static void identify(GtkButton *button, gpointer data) {
    (void)button;
    Editor *e = data;
    if (!e->state)
        return;
    GdkDisplay *display = gdk_display_get_default();
    GPtrArray *windows = g_ptr_array_new_with_free_func(destroy_window);
    for (int n = 0; n < gdk_display_get_n_monitors(display); ++n) {
        GdkMonitor *monitor = gdk_display_get_monitor(display, n);
        GdkRectangle area;
        gdk_monitor_get_geometry(monitor, &area);
        GString *text = g_string_new(NULL);
        for (guint i = 0; i < e->state->heads->len; ++i) {
            DisplayHead *h = e->state->heads->pdata[i];
            int w, t;
            display_head_size(h, &w, &t);
            if (!h->enabled || h->x != area.x || h->y != area.y)
                continue;
            g_string_append_printf(
                text, "%s<span size='64000' weight='bold'>%u</span>\n<b>%s</b>%s%s", text->len ? "\n\n" : "",
                i + 1, h->name, h->description ? "\n" : "", h->description ? h->description : "");
        }
        if (!text->len) {
            g_string_free(text, TRUE);
            continue;
        }
        GtkWidget *window = gtk_window_new(GTK_WINDOW_POPUP);
        gtk_window_set_title(GTK_WINDOW(window), "Display identification");
        gtk_window_set_accept_focus(GTK_WINDOW(window), FALSE);
        GtkWidget *label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(label), text->str);
        gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
        gtk_container_set_border_width(GTK_CONTAINER(window), 28);
        gtk_container_add(GTK_CONTAINER(window), label);
        g_string_free(text, TRUE);
        if (e->wayland && gtk_layer_is_supported()) {
            gtk_layer_init_for_window(GTK_WINDOW(window));
            gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-display-identify");
            gtk_layer_set_monitor(GTK_WINDOW(window), monitor);
            gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
            gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
            gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
            gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
            gtk_layer_set_margin(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_TOP, 64);
            gtk_layer_set_margin(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_LEFT, 40);
        } else {
            gtk_window_move(GTK_WINDOW(window), area.x + 40, area.y + 64);
        }
        gtk_widget_show_all(window);
        g_ptr_array_add(windows, window);
    }
    g_timeout_add_seconds(4, close_identify, windows);
}

/* The rollback guard. It outlives the editor: if the editor closes, crashes or the
 * confirmation times out, it restores the layout recorded before the change. It
 * also reverts at once when a display is plugged or unplugged during the countdown,
 * and drops outputs that disappeared so the restored layout stays visible. */
static void editor_free(Editor *e);

typedef struct {
    Editor *editor;
    GPid guard;
    int left, status;
    gboolean done;
} Confirm;

static gboolean tick(gpointer data) {
    Confirm *c = data;
    Editor *e = c->editor;
    /* The guard ends early only when the connected displays changed. */
    if (!c->done && waitpid(c->guard, &c->status, WNOHANG) == c->guard) {
        c->done = TRUE;
        e->unplugged = WIFEXITED(c->status) && WEXITSTATUS(c->status) == GUARD_HOTPLUG;
        if (e->dialog)
            gtk_dialog_response(GTK_DIALOG(e->dialog), GTK_RESPONSE_CANCEL);
        return G_SOURCE_CONTINUE;
    }
    if (--c->left <= 0) {
        if (e->dialog)
            gtk_dialog_response(GTK_DIALOG(e->dialog), GTK_RESPONSE_CANCEL);
        return G_SOURCE_CONTINUE;
    }
    if (e->dialog)
        gtk_message_dialog_format_secondary_text(
            GTK_MESSAGE_DIALOG(e->dialog), "Restoring the previous layout in %d seconds.", c->left);
    return G_SOURCE_CONTINUE;
}

static void detach(gpointer data) {
    (void)data;
    setsid();
}

static void apply(GtkButton *button, gpointer data) {
    (void)button;
    Editor *e = data;
    if (!e->state || e->applying)
        return;
    gboolean enabled = FALSE;
    for (guint i = 0; i < e->state->heads->len; ++i)
        enabled |= ((DisplayHead *)e->state->heads->pdata[i])->enabled;
    if (!enabled) {
        status(e, "Keep at least one display enabled.");
        return;
    }
    g_autoptr(GError) error = NULL;
    DisplayState *actual = display_read(e->wayland, &error);
    if (!actual) {
        status(e, error->message);
        return;
    }
    g_auto(GStrv) before = display_command(actual, NULL);
    display_free(actual);
    if (!g_strv_equal((const char *const *)before, (const char *const *)e->baseline)) {
        reload(e);
        status(e, "The display layout changed. Review the current displays and try again.");
        return;
    }
    g_auto(GStrv) candidate = display_command(e->state, NULL);
    if (!display_run(candidate, TRUE, &error)) {
        status(e, error->message);
        return;
    }
    g_auto(GStrv) watcher = g_new0(char *, g_strv_length(before) + 3);
    /* The guard is stillo-displays itself, so it outlives this page and even Settings. */
    watcher[0] = g_strdup("stillo-displays");
    watcher[1] = g_strdup("--guard");
    for (guint i = 0; before[i]; ++i)
        watcher[i + 2] = g_strdup(before[i]);
    GPid pid;
    int pipe_fd;
    if (!g_spawn_async_with_pipes(NULL, watcher, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_SEARCH_PATH, detach, NULL,
                                  &pid, &pipe_fd, NULL, NULL, &error)) {
        status(e, error->message);
        return;
    }
    e->applying = TRUE;
    e->unplugged = FALSE;
    Confirm c = {.editor = e, .guard = pid, .left = 16};
    gboolean keep = FALSE;
    char *preferred = NULL;
    for (guint i = 0; i < e->state->heads->len; ++i) {
        DisplayHead *h = e->state->heads->pdata[i];
        if (h->primary && h->enabled)
            preferred = g_strdup(h->name);
    }
    if (display_run(candidate, FALSE, &error)) {
        e->dialog = gtk_message_dialog_new(
            GTK_WINDOW(gtk_widget_get_toplevel(e->root)), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            GTK_MESSAGE_OTHER, GTK_BUTTONS_NONE, "Keep this display layout?");
        g_object_add_weak_pointer(G_OBJECT(e->dialog), (gpointer *)&e->dialog);
        gtk_dialog_add_buttons(GTK_DIALOG(e->dialog), "Revert", GTK_RESPONSE_CANCEL,
                               "Keep Changes", GTK_RESPONSE_ACCEPT, NULL);
        gtk_dialog_set_default_response(GTK_DIALOG(e->dialog), GTK_RESPONSE_CANCEL);
        gtk_style_context_add_class(gtk_widget_get_style_context(
            gtk_dialog_get_widget_for_response(GTK_DIALOG(e->dialog), GTK_RESPONSE_ACCEPT)), "suggested-action");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(e->dialog),
                                                 "Restoring the previous layout in 16 seconds.");
        guint timer = g_timeout_add_seconds(1, tick, &c);
        keep = gtk_dialog_run(GTK_DIALOG(e->dialog)) == GTK_RESPONSE_ACCEPT && !c.done;
        g_source_remove(timer);
        if (e->dialog)
            gtk_widget_destroy(e->dialog);
    }
    char answer = keep ? 'K' : 'R';
    ssize_t sent = write(pipe_fd, &answer, 1);
    (void)sent;
    close(pipe_fd);
    int child_status = c.status;
    while (!c.done && waitpid(pid, &child_status, 0) < 0 && errno == EINTR) {
    }
    g_spawn_close_pid(pid);
    if (WIFEXITED(child_status) && WEXITSTATUS(child_status) == GUARD_HOTPLUG) {
        e->unplugged = TRUE;
        keep = FALSE;
    }
    e->applying = FALSE;
    if (keep)
        display_set_preferred_connector(preferred);
    g_free(preferred);
    if (e->orphaned) {
        editor_free(e); /* The page was closed during the countdown; the guard has reverted. */
        return;
    }
    reload(e);
    if (error)
        status(e, error->message);
    else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) == GUARD_FAILED)
        status(e, "The display server could not restore the previous layout.");
    else if (keep && e->state && !display_save(e->state, &error))
        status(e, error->message);
    else if (e->unplugged)
        status(e, "A display was connected or disconnected. The previous layout was restored.");
    else
        status(e, keep ? "Display layout saved." : "Previous layout restored.");
}

static gboolean hotplug_settled(gpointer data) {
    Editor *e = data;
    e->hotplug = 0;
    if (!e->root || e->applying)
        return G_SOURCE_REMOVE;
    DisplayState *now = display_read(e->wayland, NULL);
    g_autofree char *seen = now ? display_connected(now) : NULL;
    display_free(now);
    if (seen && e->connected && !g_str_equal(seen, e->connected)) {
        reload(e);
        status(e, "The connected displays changed.");
    }
    return G_SOURCE_REMOVE;
}

static void monitors_changed(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display;
    (void)monitor;
    Editor *e = data;
    if (e->hotplug)
        g_source_remove(e->hotplug);
    e->hotplug = g_timeout_add(700, hotplug_settled, e);
}

/* The editor's own look: titled cards of rows, as in Stillo Settings, around a monitor map. */
static const char STYLE[] =
    ".fg-displays .fg-group-title { font-weight: bold; font-size: 10.5pt; margin: 18px 4px 7px;"
    "  color: alpha(@theme_fg_color, 0.78); }"
    ".fg-displays .fg-card { background: @theme_base_color; border: 1px solid alpha(@theme_fg_color, 0.11);"
    "  border-radius: 14px; box-shadow: 0 1px 2px alpha(black, 0.12); }"
    ".fg-displays .fg-card separator { background: alpha(@theme_fg_color, 0.08); min-height: 1px; margin: 0 16px; }"
    ".fg-displays .fg-row { padding: 10px 16px; min-height: 30px; }"
    ".fg-displays .fg-row-title { font-weight: 500; }"
    ".fg-displays .fg-detail { color: alpha(@theme_fg_color, 0.62); font-size: 0.9em; }"
    ".fg-displays .fg-map { background: alpha(@theme_fg_color, 0.045); border-radius: 13px 13px 0 0; }"
    ".fg-displays .fg-display-name { font-size: 18pt; font-weight: 800; }"
    ".fg-displays .fg-status { padding: 10px 14px; border-radius: 10px;"
    "  background: alpha(@theme_selected_bg_color, 0.14); }"
    ".fg-displays .fg-row combobox button, .fg-displays .fg-row spinbutton { min-width: 190px; }"
    ".fg-displays .fg-row switch { margin: 2px 0; }"
    ".fg-displays .fg-toolbar button { min-height: 30px; padding: 0 14px; border-radius: 8px; }";

static GtkWidget *card(GtkWidget *body, const char *title) {
    if (title) {
        GtkWidget *heading = gtk_label_new(title);
        gtk_label_set_xalign(GTK_LABEL(heading), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(heading), "fg-group-title");
        gtk_box_pack_start(GTK_BOX(body), heading, FALSE, FALSE, 0);
    }
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-card");
    gtk_box_pack_start(GTK_BOX(body), box, FALSE, FALSE, 0);
    return box;
}

/* Keeps a combo box's drop-down list as wide as the box itself. */
static void match_width(GtkWidget *combo, GdkRectangle *box, gpointer data) {
    (void)data;
    for (GList *m = gtk_menu_get_for_attach_widget(combo); m; m = m->next)
        gtk_widget_set_size_request(m->data, box->width, -1);
}

/* One labelled row; the control takes the label as its accessible name. */
static void row(GtkWidget *group, const char *label, const char *detail, GtkWidget *control) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(group));
    if (rows)
        gtk_box_pack_start(GTK_BOX(group), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    g_list_free(rows);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    GtkWidget *texts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(texts, GTK_ALIGN_CENTER);
    GtkWidget *l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-row-title");
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), control);
    gtk_box_pack_start(GTK_BOX(texts), l, FALSE, FALSE, 0);
    if (detail) {
        GtkWidget *d = gtk_label_new(detail);
        gtk_label_set_xalign(GTK_LABEL(d), 0);
        gtk_label_set_line_wrap(GTK_LABEL(d), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(d), 38);
        gtk_style_context_add_class(gtk_widget_get_style_context(d), "fg-detail");
        gtk_box_pack_start(GTK_BOX(texts), d, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(line), texts, TRUE, TRUE, 0);
    atk_object_set_name(gtk_widget_get_accessible(control), label);
    gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
    gtk_box_pack_end(GTK_BOX(line), control, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(group), line, FALSE, FALSE, 0);
}

static void editor_free(Editor *e) {
    if (e->hotplug)
        g_source_remove(e->hotplug);
    display_free(e->state);
    g_strfreev(e->baseline);
    g_free(e->connected);
    if (e->from)
        g_array_unref(e->from);
    if (e->to)
        g_array_unref(e->to);
    g_free(e);
}

/* Children are torn down after the root's "destroy" and can still emit signals (a combo losing
 * its model, the map losing focus): cut every handler that would reach the freed editor. */
static void disconnect_tree(GtkWidget *widget, gpointer data) {
    g_signal_handlers_disconnect_by_data(widget, data);
    if (GTK_IS_CONTAINER(widget))
        gtk_container_forall(GTK_CONTAINER(widget), disconnect_tree, data);
}

static void editor_destroyed(GtkWidget *root, gpointer data) {
    Editor *e = data;
    if (e->settle_tick && e->map)
        gtk_widget_remove_tick_callback(e->map, e->settle_tick);
    e->settle_tick = 0;
    disconnect_tree(root, e);
    g_signal_handlers_disconnect_by_data(gdk_display_get_default(), e);
    e->root = NULL;
    if (e->applying)
        e->orphaned = TRUE; /* apply() is still waiting on the guard and frees it. */
    else
        editor_free(e);
}

static void unfocus(GtkWidget *root, gpointer data) {
    (void)data;
    GtkWidget *top = gtk_widget_get_toplevel(root);
    if (GTK_IS_WINDOW(top))
        gtk_window_set_focus(GTK_WINDOW(top), NULL);
}

GtkWidget *display_editor_new(void) {
    static gboolean styled;
    if (!styled) {
        GtkCssProvider *css = gtk_css_provider_new();
        gtk_css_provider_load_from_data(css, STYLE, -1, NULL);
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(css);
        styled = TRUE;
    }
    Editor *e = g_new0(Editor, 1);
    e->wayland = display_wayland_session();
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    e->root = body;
    gtk_style_context_add_class(gtk_widget_get_style_context(body), "fg-displays");

    /* The page's actions: identify and reload on the left, apply on the right. */
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(toolbar), "fg-toolbar");
    gtk_widget_set_margin_bottom(toolbar, 14);
    GtkWidget *ident = gtk_button_new_with_label("Identify");
    gtk_widget_set_tooltip_text(ident, "Show each display's number on its screen");
    gtk_box_pack_start(GTK_BOX(toolbar), ident, FALSE, FALSE, 0);
    GtkWidget *refresh = gtk_button_new_from_icon_name("view-refresh-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(refresh, "Reload connected displays");
    atk_object_set_name(gtk_widget_get_accessible(refresh), "Reload displays");
    gtk_box_pack_start(GTK_BOX(toolbar), refresh, FALSE, FALSE, 0);
    e->apply = gtk_button_new_with_label("Apply");
    gtk_style_context_add_class(gtk_widget_get_style_context(e->apply), "suggested-action");
    gtk_box_pack_end(GTK_BOX(toolbar), e->apply, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), toolbar, FALSE, FALSE, 0);

    /* Arrangement: the map, then mirroring. */
    GtkWidget *arrangement = card(body, NULL);
    e->map = gtk_drawing_area_new();
    gtk_widget_set_size_request(e->map, 300, 290);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->map), "fg-map");
    atk_object_set_description(gtk_widget_get_accessible(e->map),
                               "Drag a display to arrange it; it snaps flush and lines up with its neighbours. "
                               "Arrow keys nudge the selected display, Shift+arrow moves it further.");
    gtk_widget_set_can_focus(e->map, TRUE);
    atk_object_set_name(gtk_widget_get_accessible(e->map), "Display arrangement");
    gtk_widget_add_events(e->map, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                                      GDK_KEY_PRESS_MASK);
    gtk_box_pack_start(GTK_BOX(arrangement), e->map, FALSE, FALSE, 0);
    e->mirror = gtk_switch_new();
    row(arrangement, "Mirror displays", "Show the same picture on every display.", e->mirror);

    /* The selected display. */
    GtkWidget *heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(heading, 24);
    gtk_widget_set_margin_bottom(heading, 10);
    gtk_widget_set_margin_start(heading, 4);
    gtk_box_pack_start(GTK_BOX(body), heading, FALSE, FALSE, 0);
    GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_box_pack_start(GTK_BOX(heading), names, TRUE, TRUE, 0);
    e->name = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(e->name), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->name), "fg-display-name");
    gtk_box_pack_start(GTK_BOX(names), e->name, FALSE, FALSE, 0);
    e->model = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(e->model), 0);
    gtk_label_set_ellipsize(GTK_LABEL(e->model), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->model), "fg-detail");
    gtk_box_pack_start(GTK_BOX(names), e->model, FALSE, FALSE, 0);
    /* Picks the display the rows below edit; clicking one in the map does the same. */
    e->monitor = gtk_combo_box_text_new();
    atk_object_set_name(gtk_widget_get_accessible(e->monitor), "Display");
    gtk_widget_set_tooltip_text(e->monitor, "Choose the display to change");
    gtk_widget_set_valign(e->monitor, GTK_ALIGN_CENTER);
    gtk_box_pack_end(GTK_BOX(heading), e->monitor, FALSE, FALSE, 0);
    GtkWidget *general = card(body, NULL);
    e->enabled = gtk_switch_new();
    row(general, "Enabled", NULL, e->enabled);
    e->primary = gtk_switch_new();
    row(general, "Preferred display", "The top bar, dock and new windows use this display.", e->primary);

    GtkWidget *picture = card(body, "Picture");
    e->modes = gtk_combo_box_text_new();
    row(picture, "Resolution and refresh", NULL, e->modes);
    e->rotation = gtk_combo_box_text_new();
    const char *rot[] = {"Landscape", "Portrait left", "Inverted",         "Portrait right",
                         "Flipped",   "Flipped left",  "Flipped inverted", "Flipped right"};
    for (int i = 0; i < (e->wayland ? 8 : 4); ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(e->rotation), rot[i]);
    row(picture, "Orientation", NULL, e->rotation);
    e->scale = gtk_combo_box_text_new();
    for (gsize i = 0; i < G_N_ELEMENTS(scales); ++i) {
        char id[G_ASCII_DTOSTR_BUF_SIZE];
        g_autofree char *name = g_strdup_printf("%d%%", (int)(scales[i] * 100 + 0.5));
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(e->scale), g_ascii_dtostr(id, sizeof id, scales[i]), name);
    }
    row(picture, e->wayland ? "Scale" : "Scale (all displays)",
        e->wayland ? "Makes text and apps larger on this display."
                   : "Xorg scales every display together. The Wayland session can scale each one.",
        e->scale);

    GtkWidget *position = card(body, "Position");
    e->x = gtk_spin_button_new_with_range(e->wayland ? -65535 : 0, 65535, 1);
    e->y = gtk_spin_button_new_with_range(e->wayland ? -65535 : 0, 65535, 1);
    row(position, "Horizontal position", NULL, e->x);
    row(position, "Vertical position", "Or drag the display in the map above.", e->y);

    /* A wrap width makes GTK drop the list below the box, like a menu, instead of laying it
     * over the box around the current item with scroll arrows. */
    GtkWidget *combos[] = {e->monitor, e->modes, e->rotation, e->scale};
    for (gsize i = 0; i < G_N_ELEMENTS(combos); ++i) {
        gtk_combo_box_set_wrap_width(GTK_COMBO_BOX(combos[i]), 1);
        g_signal_connect(combos[i], "size-allocate", G_CALLBACK(match_width), NULL);
    }

    e->status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(e->status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(e->status), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->status), "fg-status");
    gtk_widget_set_margin_top(e->status, 18);
    gtk_widget_set_no_show_all(e->status, TRUE);
    gtk_box_pack_start(GTK_BOX(body), e->status, FALSE, FALSE, 0);
    g_signal_connect(e->monitor, "changed", G_CALLBACK(choose), e);
    g_signal_connect(e->modes, "changed", G_CALLBACK(stage), e);
    g_signal_connect(e->rotation, "changed", G_CALLBACK(stage), e);
    g_signal_connect(e->enabled, "notify::active", G_CALLBACK(toggled), e);
    g_signal_connect(e->mirror, "notify::active", G_CALLBACK(mirror_toggled), e);
    g_signal_connect(e->primary, "notify::active", G_CALLBACK(primary_toggled), e);
    g_signal_connect(e->x, "value-changed", G_CALLBACK(stage), e);
    g_signal_connect(e->y, "value-changed", G_CALLBACK(stage), e);
    g_signal_connect(e->scale, "changed", e->wayland ? G_CALLBACK(stage) : G_CALLBACK(interface_scale), e);
    g_signal_connect(e->apply, "clicked", G_CALLBACK(apply), e);
    g_signal_connect(ident, "clicked", G_CALLBACK(identify), e);
    g_signal_connect_swapped(refresh, "clicked", G_CALLBACK(reload), e);
    g_signal_connect(e->map, "draw", G_CALLBACK(draw), e);
    g_signal_connect(e->map, "button-press-event", G_CALLBACK(press), e);
    g_signal_connect(e->map, "button-release-event", G_CALLBACK(release), e);
    g_signal_connect(e->map, "motion-notify-event", G_CALLBACK(motion), e);
    g_signal_connect(e->map, "key-press-event", G_CALLBACK(key), e);
    g_signal_connect(e->map, "focus-in-event", G_CALLBACK(refocus), NULL);
    g_signal_connect(e->map, "focus-out-event", G_CALLBACK(refocus), NULL);
    GdkDisplay *display = gdk_display_get_default();
    g_signal_connect(display, "monitor-added", G_CALLBACK(monitors_changed), e);
    g_signal_connect(display, "monitor-removed", G_CALLBACK(monitors_changed), e);
    g_signal_connect(body, "destroy", G_CALLBACK(editor_destroyed), e);
    g_signal_connect(body, "map", G_CALLBACK(unfocus), NULL);
    gtk_widget_set_sensitive(e->apply, FALSE);
    reload(e);
    gtk_widget_show_all(body);
    gtk_widget_hide(e->status);
    return body;
}
