#include "../motion/animation.h"
#include "overview-motion.h"
#include <gdk/gdkx.h>

enum { DURATION_MS = 210 };

struct Motion {
    GtkWidget *window, *face;
    gboolean side, closing;
    double visible, from;
    guint tick;
    gulong first_draw;
};

static gboolean position_face(GtkOverlay *overlay, GtkWidget *child, GdkRectangle *box, gpointer data) {
    (void)child;
    struct Motion *m = data;
    int offset = (int)((1.0 - m->visible) * (m->side ? 34 : 24) + 0.5);
    *box = (GdkRectangle){m->side ? offset : 0, m->side ? 0 : offset,
        gtk_widget_get_allocated_width(GTK_WIDGET(overlay)), gtk_widget_get_allocated_height(GTK_WIDGET(overlay))};
    return TRUE;
}

static void shape_face(struct Motion *m) {
    GdkWindow *window = gtk_widget_get_window(m->window);
    if (!window || !GDK_IS_X11_DISPLAY(gtk_widget_get_display(m->window)) ||
        gdk_screen_is_composited(gtk_widget_get_screen(m->window))) return;
    int w = gtk_widget_get_allocated_width(m->window), h = gtk_widget_get_allocated_height(m->window);
    int radius = MIN(22, MIN(w,h)/2);
    int offset = (int)((1.0 - m->visible) * 24 + 0.5);
    cairo_region_t *region = cairo_region_create();
    for (int y = 0; y + offset < h; y++) {
        int dy = MAX(0, radius - MIN(y+1, h-y)), inset = 0;
        while ((radius-inset)*(radius-inset) + dy*dy > radius*radius) inset++;
        cairo_rectangle_int_t strip = {inset, y + offset, w - 2*inset, 1};
        cairo_region_union_rectangle(region, &strip);
    }
    gdk_window_shape_combine_region(window, region, 0, 0);
    cairo_region_destroy(region);
}

static void allocated(GtkWidget *widget, GtkAllocation *box, gpointer data) {
    (void)widget; (void)box;
    shape_face(data);
}

static void paint_position(GtkWidget *overlay, struct Motion *m) {
    gtk_widget_set_opacity(m->face, 0.55 + 0.45 * m->visible);
    gtk_widget_queue_allocate(overlay);
    shape_face(m);
}

static gboolean move(GtkWidget *overlay, double ease, gpointer data) {
    struct Motion *m = data;
    m->visible = m->from + ((m->closing ? 0.0 : 1.0) - m->from) * ease;
    paint_position(overlay, m);
    if (ease < 1) return G_SOURCE_CONTINUE;
    m->tick = 0;
    if (m->closing) gtk_widget_destroy(m->window);
    return G_SOURCE_REMOVE;
}

static gboolean start_open(GtkWidget *overlay, cairo_t *cr, gpointer data) {
    (void)cr;
    struct Motion *m = data;
    g_clear_signal_handler(&m->first_draw, overlay);
    /* This frame's update phase has passed. The first animation tick now
     * belongs to the frame after the initial overview paint. */
    fg_animate(overlay, &m->tick, DURATION_MS, FG_SMOOTHSTEP, FALSE, move, m);
    return FALSE;
}

GtkWidget *fg_overview_motion_new(GtkWidget *window, GtkWidget *face, gboolean side) {
    GtkWidget *overlay = gtk_overlay_new();
    GtkWidget *base = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(overlay), base);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), face);
    struct Motion *m = g_new0(struct Motion, 1);
    m->window = window;
    m->face = face;
    m->side = side;
    g_object_set_data_full(G_OBJECT(overlay), "fg-motion", m, g_free);
    g_signal_connect(overlay, "get-child-position", G_CALLBACK(position_face), m);
    g_signal_connect(overlay, "size-allocate", G_CALLBACK(allocated), m);
    return overlay;
}

void fg_overview_motion_set_open(GtkWidget *overlay, gboolean open) {
    struct Motion *m = g_object_get_data(G_OBJECT(overlay), "fg-motion");
    if ((m->tick || m->first_draw) && m->closing == !open) return;
    g_clear_signal_handler(&m->first_draw, overlay);
    m->closing = !open;
    m->from = m->visible;
    guint ms = DURATION_MS * (open ? 1 - m->from : m->from);
    paint_position(overlay, m);
    /* Xorg renders the previews, blurred backdrop and application icons in
     * this window. Cold first-paint work must not consume the opening time. */
    if (open && m->from == 0 && GDK_IS_X11_DISPLAY(gtk_widget_get_display(overlay))) {
        gboolean enabled;
        g_object_get(gtk_widget_get_settings(overlay), "gtk-enable-animations", &enabled, NULL);
        if (enabled) {
            m->first_draw = g_signal_connect(overlay, "draw", G_CALLBACK(start_open), m);
            gtk_widget_queue_draw(overlay);
            return;
        }
    }
    fg_animate(overlay, &m->tick, ms, FG_SMOOTHSTEP, FALSE, move, m);
}

gboolean fg_overview_motion_is_closing(GtkWidget *overlay) {
    struct Motion *m = g_object_get_data(G_OBJECT(overlay), "fg-motion");
    return m->closing;
}
