#include "panel-motion.h"
#include "../motion/animation.h"
#include <gdk/gdkx.h>

/* On Wayland, a window destroyed while a button is held on it never hears the release. GTK then counts the
 * button as held for good, and no other window of the shell notices the pointer until the next click on one:
 * a hidden dock did not come back at the screen edge. So such a window waits for the release. */
static gboolean button_held(GtkWidget *window) {
    GdkDisplay *display = gtk_widget_get_display(window);
    GdkWindow *surface = gtk_widget_get_window(window);
    if (GDK_IS_X11_DISPLAY(display) || !surface) return FALSE;
    GdkModifierType state = 0;
    gdk_window_get_device_position(surface, gdk_seat_get_pointer(gdk_display_get_default_seat(display)),
                                   NULL, NULL, &state);
    return (state & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK | GDK_BUTTON3_MASK)) != 0;
}

static const char wait_key[] = "fg-destroy-wait";

static void stop_waiting(gpointer source) {
    g_source_remove(GPOINTER_TO_UINT(source));
}

static gboolean released(gpointer window) {
    if (button_held(window)) return G_SOURCE_CONTINUE;
    g_object_steal_data(G_OBJECT(window), wait_key); /* this source ends by returning */
    gtk_widget_destroy(window);
    return G_SOURCE_REMOVE;
}

void fg_destroy_after_release(GtkWidget *window) {
    if (!button_held(window)) {
        gtk_widget_destroy(window);
        return;
    }
    if (!g_object_get_data(G_OBJECT(window), wait_key))
        g_object_set_data_full(G_OBJECT(window), wait_key, GUINT_TO_POINTER(g_timeout_add(20, released, window)),
                               stop_waiting);
}

void fg_destroy_cancel(GtkWidget *window) {
    g_object_set_data(G_OBJECT(window), wait_key, NULL);
}

/* Quick Settings and the notification center trade margins inside a fixed holder.
 * A flat Xorg panel has no shadow or space for a slide. */
static void place_face(FgPanelMotion *panel) {
    int travel = panel->shadow ? 14 : 0;
    int offset = (int)((1.0 - panel->visible) * travel + 0.5);
    gtk_widget_set_margin_top(panel->face, travel - offset);
    gtk_widget_set_margin_bottom(panel->face, panel->shadow + offset);
    gtk_widget_set_opacity(panel->face, panel->shadow ? panel->visible : 1.0);
}

void fg_panel_motion_init(FgPanelMotion *panel, GtkWidget *face, int shadow) {
    *panel = (FgPanelMotion){.face = face, .shadow = shadow};
    place_face(panel);
}

static gboolean move(GtkWidget *window, double t, gpointer data) {
    FgPanelMotion *panel = data;
    panel->visible = panel->from + ((panel->closing ? 0.0 : 1.0) - panel->from) * t;
    place_face(panel);
    if (t < 1) return G_SOURCE_CONTINUE;
    panel->tick = 0;
    if (panel->closing) fg_destroy_after_release(window);
    return G_SOURCE_REMOVE;
}

void fg_panel_motion_set_open(FgPanelMotion *panel, GtkWidget *window, gboolean open) {
    panel->closing = !open;
    if (open) fg_destroy_cancel(window);
    panel->from = panel->visible;
    guint ms = panel->shadow ? (open ? 240 * (1 - panel->from) : 160 * panel->from) : 0;
    fg_animate(window, &panel->tick, ms, open ? FG_OUT_CUBIC : FG_IN_CUBIC, FALSE, move, panel);
}
