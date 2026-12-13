#include "overview-motion.h"
#include <gdk/gdkx.h>

struct Motion {
    GtkWidget *window, *face;
    gboolean side, closing;
    double visible, from;
    gint64 start, duration;
    guint tick;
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

static gboolean move(GtkWidget *overlay, GdkFrameClock *clock, gpointer data) {
    struct Motion *m = data;
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    if (!m->start) m->start = now;
    double t = CLAMP((double)(now - m->start) / m->duration, 0, 1);
    /* Smoothstep starts and lands at zero velocity in either direction. */
    double ease = t*t*(3 - 2*t);
    m->visible = m->from + ((m->closing ? 0.0 : 1.0) - m->from) * ease;
    paint_position(overlay, m);
    if (t < 1) return G_SOURCE_CONTINUE;
    m->tick = 0;
    if (m->closing) gtk_widget_destroy(m->window);
    return G_SOURCE_REMOVE;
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
    if (m->tick && m->closing == !open) return;
    m->closing = !open;
    gboolean enabled = TRUE;
    g_object_get(gtk_widget_get_settings(m->window), "gtk-enable-animations", &enabled, NULL);
    m->from = m->visible;
    m->start = 0;
    m->duration = (gint64)(210000 * (open ? 1-m->from : m->from));
    if (!enabled || m->duration < 1000) {
        if (m->tick) gtk_widget_remove_tick_callback(overlay, m->tick);
        m->tick = 0;
        m->visible = open;
        paint_position(overlay, m);
        if (!open) gtk_widget_destroy(m->window);
        return;
    }
    paint_position(overlay, m);
    if (!m->tick) m->tick = gtk_widget_add_tick_callback(overlay, move, m, NULL);
}

gboolean fg_overview_motion_is_closing(GtkWidget *overlay) {
    struct Motion *m = g_object_get_data(G_OBJECT(overlay), "fg-motion");
    return m->closing;
}
