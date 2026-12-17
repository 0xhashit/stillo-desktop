/* A single-head live VM only. vm/check-hover requests one bounded sample.
 * No recording of pointer events, labels, window contents or application IDs. */
#include "shell.h"

typedef struct {
    guint crossings;
    gint64 layout_us, paint_us;
    GdkFrameTimings *timings;
} Frame;

typedef struct {
    GtkWidget *bar, *launcher;
    GdkMonitor *monitor;
    GFileMonitor *requests;
    GdkFrameClock *clock;
    GArray *frames;
    gint64 start_us, layout_us;
    guint crossings, timer;
    gboolean drawn;
} Probe;

static void crossing(GtkWidget *launcher, GtkStateFlags previous, Probe *p) {
    if ((gtk_widget_get_state_flags(launcher) ^ previous) & GTK_STATE_FLAG_PRELIGHT)
        p->crossings++;
}

static void before_paint(GdkFrameClock *clock, Probe *p) {
    (void)clock;
    p->start_us = g_get_monotonic_time();
    p->layout_us = -1;
    p->drawn = FALSE;
}

/* GTK's container idle sizer validates CSS in ::layout. Include all update,
 * style validation and size allocation work, including repeated layout passes. */
static void layout_done(GdkFrameClock *clock, Probe *p) {
    (void)clock;
    p->layout_us = g_get_monotonic_time() - p->start_us;
}

static gboolean drawing(GtkWidget *bar, cairo_t *cr, Probe *p) {
    (void)bar; (void)cr;
    p->drawn = TRUE;
    return FALSE;
}

static void painted(GdkFrameClock *clock, Probe *p) {
    /* Keep every requested tick. Two crossings can cancel the hover
     * before validation, leaving no pixels to repaint on this tick. */
    if (!p->start_us) return;
    Frame frame = {p->crossings, p->layout_us, p->drawn ? g_get_monotonic_time() : 0,
                   gdk_frame_timings_ref(gdk_frame_clock_get_current_timings(clock))};
    g_array_append_val(p->frames, frame);
    p->crossings = 0;
    p->start_us = 0;
}

static void publish(const char *name, const char *text) {
    g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
    g_file_set_contents(path, text, -1, NULL);
}

static void clear_frame(gpointer data) {
    Frame *frame = data;
    gdk_frame_timings_unref(frame->timings);
}

static void disconnect_probe(Probe *p) {
    gdk_frame_clock_end_updating(p->clock);
    g_signal_handlers_disconnect_by_data(p->clock, p);
    g_signal_handlers_disconnect_by_data(p->bar, p);
    g_signal_handlers_disconnect_by_data(p->launcher, p);
    g_clear_object(&p->clock);
}

static gboolean finish(gpointer data) {
    Probe *p = data;
    p->timer = 0;
    disconnect_probe(p);
    /* Keep timing references until now so asynchronous presentation feedback
     * has a chance to arrive. Zero means unknown, never a successful present. */
    g_autoptr(GString) result = g_string_new(NULL);
    for (guint i = 0; i < p->frames->len; i++) {
        Frame f = g_array_index(p->frames, Frame, i);
        gint64 present = f.paint_us && gdk_frame_timings_get_complete(f.timings)
                         ? gdk_frame_timings_get_presentation_time(f.timings) : 0;
        g_string_append_printf(result, "%u %" G_GINT64_FORMAT " %" G_GINT64_FORMAT
                               " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT
                               " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT "\n",
                               f.crossings, f.layout_us, f.paint_us, present,
                               gdk_frame_timings_get_refresh_interval(f.timings),
                               gdk_frame_timings_get_frame_time(f.timings),
                               gdk_frame_timings_get_frame_counter(f.timings));
    }
    publish("stillo-hover.result", result->str);
    g_clear_pointer(&p->frames, g_array_unref);
    return G_SOURCE_REMOVE;
}

static void requested(GFileMonitor *watch, GFile *file, GFile *other, GFileMonitorEvent event, Probe *p) {
    (void)watch; (void)file; (void)other;
    if (event != G_FILE_MONITOR_EVENT_CREATED || p->timer || !gtk_widget_get_mapped(p->bar)) return;
    int x, y;
    GtkAllocation a;
    GdkRectangle area;
    gdk_monitor_get_geometry(p->monitor, &area);
    gtk_widget_get_allocation(p->launcher, &a);
    if (!gtk_widget_translate_coordinates(p->launcher, p->bar, a.width / 2, a.height / 2, &x, &y)) return;
    p->clock = g_object_ref(gtk_widget_get_frame_clock(p->bar));
    p->frames = g_array_sized_new(FALSE, FALSE, sizeof(Frame), 512);
    g_array_set_clear_func(p->frames, clear_frame);
    p->crossings = 0;
    g_signal_connect(p->launcher, "state-flags-changed", G_CALLBACK(crossing), p);
    g_signal_connect(p->clock, "before-paint", G_CALLBACK(before_paint), p);
    g_signal_connect_after(p->clock, "layout", G_CALLBACK(layout_done), p);
    g_signal_connect(p->bar, "draw", G_CALLBACK(drawing), p);
    g_signal_connect_after(p->clock, "after-paint", G_CALLBACK(painted), p);
    /* Request continuous updates only during sampling. The actual input
     * and GTK still determine whether layout or paint is necessary. */
    gdk_frame_clock_begin_updating(p->clock);
    p->timer = g_timeout_add(5000, finish, p);
    g_autofree char *target = g_strdup_printf("%d %d %d %d %d", x, y, area.width, area.height,
                                             gdk_monitor_get_refresh_rate(p->monitor));
    publish("stillo-hover.ready", target);
}

static void probe_free(gpointer data) {
    Probe *p = data;
    if (p->timer) {
        g_source_remove(p->timer);
        disconnect_probe(p);
        g_array_unref(p->frames);
    }
    g_object_unref(p->requests);
    g_object_unref(p->monitor);
    g_object_unref(p->launcher);
    g_free(p);
}

void fg_hover_probe_install(GtkWidget *bar, GtkWidget *launcher, GdkMonitor *monitor) {
    if (!g_file_test("/run/stillo-hover-test", G_FILE_TEST_EXISTS) ||
        !g_file_test("/etc/stillo-live", G_FILE_TEST_EXISTS) ||
        gdk_display_get_n_monitors(gtk_widget_get_display(bar)) != 1) return;
    g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "stillo-hover.request", NULL);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    GFileMonitor *requests = g_file_monitor_file(file, G_FILE_MONITOR_NONE, NULL, NULL);
    if (!requests) return;
    Probe *p = g_new0(Probe, 1);
    p->bar = bar;
    p->monitor = g_object_ref(monitor);
    p->launcher = g_object_ref(launcher);
    p->requests = requests;
    g_signal_connect(requests, "changed", G_CALLBACK(requested), p);
    g_object_set_data_full(G_OBJECT(bar), "fg-hover-probe", p, probe_free);
}
