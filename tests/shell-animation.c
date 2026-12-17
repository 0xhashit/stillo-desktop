#include "overview-motion.h"
#include "panel-motion.h"
#include <gdk/gdkx.h>

static void set_motion(gboolean enabled) {
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", enabled, NULL);
}

static void iterate(gint64 until) {
    g_assert_cmpint(g_get_monotonic_time(), <, until);
    g_main_context_iteration(NULL, FALSE);
    g_usleep(1000);
}

static void panel_reversal(void) {
    set_motion(TRUE);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *face = gtk_label_new("Quick Settings");
    gtk_container_add(GTK_CONTAINER(window), face);
    FgPanelMotion panel;
    fg_panel_motion_init(&panel, face, 30);
    gtk_widget_show_all(window);
    fg_panel_motion_set_open(&panel, window, TRUE);
    g_assert_cmpuint(panel.tick, !=, 0);
    gint64 until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (panel.visible < 0.3) iterate(until);
    double visible = panel.visible;
    fg_panel_motion_set_open(&panel, window, FALSE);
    g_assert_cmpfloat(panel.from, ==, visible);
    g_assert_true(panel.closing);
    fg_panel_motion_set_open(&panel, window, TRUE);
    g_assert_false(panel.closing);
    g_assert_cmpfloat(panel.from, ==, visible);
    while (panel.tick) iterate(until);
    g_assert_cmpfloat(panel.visible, ==, 1.0);
    g_assert_cmpint(gtk_widget_get_margin_top(face), ==, 14);
    g_assert_cmpint(gtk_widget_get_margin_bottom(face), ==, 30);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_widget_destroyed), &window);
    fg_panel_motion_set_open(&panel, window, FALSE);
    set_motion(FALSE);
    while (window) iterate(until);
    g_assert_cmpuint(panel.tick, ==, 0);
}

static void overview_reduced(void) {
    set_motion(FALSE);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *face = gtk_label_new("Applications");
    GtkWidget *motion = fg_overview_motion_new(window, face, TRUE);
    gtk_container_add(GTK_CONTAINER(window), motion);
    gtk_widget_show_all(window);
    fg_overview_motion_set_open(motion, TRUE);
    g_assert_cmpfloat(gtk_widget_get_opacity(face), ==, 1);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_widget_destroyed), &window);
    fg_overview_motion_set_open(motion, FALSE);
    g_assert_null(window);
}

static void overview_interruption(void) {
    set_motion(TRUE);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *face = gtk_label_new("Applications");
    GtkWidget *motion = fg_overview_motion_new(window, face, FALSE);
    gtk_container_add(GTK_CONTAINER(window), motion);
    gtk_widget_show_all(window);
    fg_overview_motion_set_open(motion, TRUE);
    g_assert_cmpfloat(gtk_widget_get_opacity(face), <, 1);
    gint64 until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (gtk_widget_get_opacity(face) < 0.7) iterate(until);
    fg_overview_motion_set_open(motion, FALSE);
    g_assert_true(fg_overview_motion_is_closing(motion));
    fg_overview_motion_set_open(motion, TRUE);
    g_assert_false(fg_overview_motion_is_closing(motion));
    while (gtk_widget_get_opacity(face) < 1) iterate(until);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_widget_destroyed), &window);
    fg_overview_motion_set_open(motion, FALSE);
    while (window) iterate(until);
}

struct ColdDraw {
    gboolean drawn;
    double opacity;
    guint intermediate;
};

static gboolean cold_draw(GtkWidget *face, cairo_t *cr, gpointer data) {
    (void)cr;
    struct ColdDraw *sample = data;
    double opacity = gtk_widget_get_opacity(face);
    if (!sample->drawn) {
        sample->drawn = TRUE;
        /* Simulate a first XComposite capture and icon decode taking longer
         * than the whole transition. The next paint must still animate. */
        g_usleep(270 * G_TIME_SPAN_MILLISECOND);
    } else if (opacity > sample->opacity && opacity < 1) sample->intermediate++;
    sample->opacity = opacity;
    return FALSE;
}

static void overview_cold_open(void) {
    if (!GDK_IS_X11_DISPLAY(gdk_display_get_default())) {
        g_test_skip("The Xorg shell paints its own overview");
        return;
    }
    set_motion(TRUE);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(window), 320, 160);
    GtkWidget *face = gtk_label_new("Applications");
    struct ColdDraw sample = {0};
    g_signal_connect(face, "draw", G_CALLBACK(cold_draw), &sample);
    GtkWidget *motion = fg_overview_motion_new(window, face, FALSE);
    gtk_container_add(GTK_CONTAINER(window), motion);
    gtk_widget_show_all(window);
    fg_overview_motion_set_open(motion, TRUE);
    gint64 until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (sample.opacity < 1) iterate(until);
    g_test_message("%u intermediate overview paints after cold draw", sample.intermediate);
    g_assert_cmpuint(sample.intermediate, >=, 2);
    gtk_widget_destroy(window);
}

int main(int argc, char **argv) {
    gtk_test_init(&argc, &argv, NULL);
    g_test_add_func("/shell/panel/reverse", panel_reversal);
    g_test_add_func("/shell/overview/interrupt", overview_interruption);
    g_test_add_func("/shell/overview/cold-open", overview_cold_open);
    g_test_add_func("/shell/overview/reduced", overview_reduced);
    return g_test_run();
}
