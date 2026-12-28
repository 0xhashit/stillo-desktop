/* Wayland popups (the notification center, quick settings) cover the free area of their own output, so a
 * click there outside the cards closes them. A click on another output would land in some window while
 * the popup still holds the keyboard. These clear overlay surfaces cover every other output for as long
 * as the popup is open: a click on one of them closes the popup and gives the keyboard back. */
#include "shell.h"
#include "panel-motion.h"
#include <gtk-layer-shell.h>
#include <gdk/gdkx.h>

struct FgOutsideCatcher {
    GPtrArray *windows;
    void (*close)(void);
};

static gboolean clear(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)widget; (void)data;
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    return TRUE;
}

static gboolean pressed(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget; (void)event;
    FgOutsideCatcher *catcher = data;
    if (catcher->close) catcher->close();
    return TRUE;
}

FgOutsideCatcher *fg_outside_catcher_new(GdkMonitor *except, void (*close)(void)) {
    FgOutsideCatcher *catcher = g_new0(FgOutsideCatcher, 1);
    catcher->windows = g_ptr_array_new_with_free_func((GDestroyNotify)fg_destroy_after_release);
    catcher->close = close;
    GdkDisplay *display = gdk_display_get_default();
    if (GDK_IS_X11_DISPLAY(display) || !gtk_layer_is_supported()) return catcher; /* Xorg: the popup's grab */
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gdk_display_get_default_screen(display));
    for (int i = 0; i < gdk_display_get_n_monitors(display); i++) {
        GdkMonitor *monitor = gdk_display_get_monitor(display, i);
        if (monitor == except) continue;
        GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(window), "Stillo Popup Edge");
        if (rgba) gtk_widget_set_visual(window, rgba);
        gtk_widget_set_app_paintable(window, TRUE);
        gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-popup-edge");
        gtk_layer_set_monitor(GTK_WINDOW(window), monitor);
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; edge++)
            gtk_layer_set_anchor(GTK_WINDOW(window), edge, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), -1); /* over that output's bar and dock too */
        gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK);
        g_signal_connect(window, "draw", G_CALLBACK(clear), NULL);
        g_signal_connect(window, "button-press-event", G_CALLBACK(pressed), catcher);
        gtk_widget_show(window);
        g_ptr_array_add(catcher->windows, window);
    }
    return catcher;
}

void fg_outside_catcher_free(FgOutsideCatcher *catcher) {
    if (!catcher) return;
    g_ptr_array_unref(catcher->windows);
    g_free(catcher);
}
