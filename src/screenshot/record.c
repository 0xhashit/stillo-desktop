/* Screen recordings: wf-recorder on Wayland (wlr-screencopy), ffmpeg's x11grab on Xorg. A small pill shows the
 * time and stops the recording; running the shortcut again stops it too. */
#include "../motion/animation.h"
#include "shot.h"
#include <glib/gstdio.h>
#include <math.h>
#include <signal.h>
#include <string.h>

static struct {
    GApplication *app;
    GSubprocess *process;
    GtkWidget *pill, *time;
    char *path, *log;
    GdkRectangle box;
    gint64 started;
    guint clock;
    bool stopping;
} rec;

bool shot_recording(void) {
    return rec.process != NULL;
}

static gboolean update_time(gpointer data) {
    (void)data;
    if (!rec.time) return G_SOURCE_REMOVE;
    gint64 s = (g_get_monotonic_time() - rec.started) / G_USEC_PER_SEC;
    char text[32];
    if (s >= 3600) g_snprintf(text, sizeof(text), "%d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
    else g_snprintf(text, sizeof(text), "%d:%02d", (int)(s / 60), (int)(s % 60));
    gtk_label_set_text(GTK_LABEL(rec.time), text);
    return G_SOURCE_CONTINUE;
}

typedef struct {
    guint tick;
    double phase;
} Pulse;

static gboolean draw_dot(GtkWidget *w, cairo_t *cr, gpointer data) {
    double phase = ((Pulse *)data)->phase;
    double alpha = 0.55 + 0.45 * (0.5 + 0.5 * cos(phase * 2 * G_PI));
    cairo_arc(cr, gtk_widget_get_allocated_width(w) / 2., gtk_widget_get_allocated_height(w) / 2., 5, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 1, 0.27, 0.23, alpha);
    cairo_fill(cr);
    return TRUE;
}

static gboolean pulse(GtkWidget *w, double phase, gpointer data) {
    Pulse *dot = data;
    dot->phase = phase;
    if (phase >= 1) dot->tick = 0;
    gtk_widget_queue_draw(w);
    return G_SOURCE_CONTINUE;
}

static void reset_pulse(GtkSettings *settings, GParamSpec *property, GtkWidget *area) {
    (void)settings; (void)property;
    Pulse *dot = g_object_get_data(G_OBJECT(area), "pulse");
    fg_animate(area, &dot->tick, 1600, FG_LINEAR, TRUE, pulse, dot);
}

static void stop_clicked(GtkButton *b, gpointer d) {
    (void)b; (void)d;
    shot_record_stop();
}

static void show_pill(void) {
    GdkDisplay *display = gdk_display_get_default();
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(display, rec.box.x + rec.box.width / 2, rec.box.y + rec.box.height / 2);
    rec.pill = shot_float_new(monitor, SHOT_FLOAT_TOP, 0, 8, 132, 36);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-shot-pill");
    shot_float_round(rec.pill, 18);
    GtkWidget *dot = gtk_drawing_area_new();
    gtk_widget_set_size_request(dot, 12, 12);
    Pulse *state = g_new0(Pulse, 1);
    g_object_set_data_full(G_OBJECT(dot), "pulse", state, g_free);
    g_signal_connect(dot, "draw", G_CALLBACK(draw_dot), state);
    g_signal_connect_object(gtk_widget_get_settings(dot), "notify::gtk-enable-animations",
                            G_CALLBACK(reset_pulse), dot, 0);
    reset_pulse(NULL, NULL, dot);
    rec.time = gtk_label_new("0:00");
    gtk_label_set_width_chars(GTK_LABEL(rec.time), 5);
    gtk_label_set_xalign(GTK_LABEL(rec.time), 0);
    GtkWidget *stop = gtk_button_new_from_icon_name("media-playback-stop-symbolic", GTK_ICON_SIZE_MENU);
    gtk_widget_set_tooltip_text(stop, "Stop Recording");
    g_signal_connect(stop, "clicked", G_CALLBACK(stop_clicked), NULL);
    gtk_box_pack_start(GTK_BOX(box), dot, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), rec.time, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), stop, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(rec.pill), box);
    gtk_widget_show_all(rec.pill);
    rec.clock = g_timeout_add(250, update_time, NULL);
}

static char *last_lines(const char *path) {
    gchar *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return g_strdup("");
    g_strchomp(text);
    char *cut = text + strlen(text);
    for (int lines = 0; cut > text && lines < 2; --cut)
        if (cut[-1] == '\n') ++lines;
    char *out = g_strdup(cut);
    g_free(text);
    return out;
}

static void finished(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    if (rec.clock) g_source_remove(rec.clock);
    rec.clock = 0;
    if (rec.pill) gtk_widget_destroy(rec.pill);
    rec.pill = rec.time = NULL;
    GStatBuf st;
    bool ok = g_stat(rec.path, &st) == 0 && st.st_size > 0;
    if (ok) {
        shot_play_sound("screen-capture");
        if (shot_setting_bool("show-thumbnail", true)) shot_thumbnail_show(rec.app, rec.path, true, rec.box);
        else shot_notify("Screen recording saved", rec.path);
    } else {
        g_autofree char *why = last_lines(rec.log);
        shot_notify("Screen recording failed", why);
        g_unlink(rec.path);
    }
    g_unlink(rec.log);
    g_clear_object(&rec.process);
    g_clear_pointer(&rec.path, g_free);
    g_clear_pointer(&rec.log, g_free);
    rec.stopping = false;
    g_application_release(rec.app);
}

bool shot_record_start(GApplication *app, GdkRectangle box, const char *output, bool audio, GError **error) {
    (void)output;
    if (rec.process) return true;
    bool wayland = shot_is_wayland();
    g_autofree char *tool = g_find_program_in_path(wayland ? "wf-recorder" : "ffmpeg");
    if (!tool) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, wayland ? "Screen recording needs wf-recorder. Install it with your package manager."
                                                                     : "Screen recording needs ffmpeg. Install it with your package manager.");
        return false;
    }
    const char *videos = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    g_autofree char *dir = videos ? g_build_filename(videos, "Screencasts", NULL)
                                  : g_build_filename(g_get_home_dir(), "Videos", "Screencasts", NULL);
    g_mkdir_with_parents(dir, 0755);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *stem = g_date_time_format(now, "Screen Recording %Y-%m-%d at %H.%M.%S");
    rec.path = g_strdup_printf("%s/%s.mp4", dir, stem);
    rec.log = g_build_filename(g_get_user_runtime_dir(), "stillo-screencast.log", NULL);
    /* H.264 wants even sizes. */
    box.width &= ~1;
    box.height &= ~1;
    rec.box = box;
    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(tool));
    if (wayland) {
        g_ptr_array_add(argv, g_strdup("-y"));
        g_ptr_array_add(argv, g_strdup("-g"));
        g_ptr_array_add(argv, g_strdup_printf("%d,%d %dx%d", box.x, box.y, box.width, box.height));
        g_ptr_array_add(argv, g_strdup("-c"));
        g_ptr_array_add(argv, g_strdup("libx264"));
        g_ptr_array_add(argv, g_strdup("-x"));
        g_ptr_array_add(argv, g_strdup("yuv420p"));
        g_ptr_array_add(argv, g_strdup("-F"));
        g_ptr_array_add(argv, g_strdup("scale=trunc(iw/2)*2:trunc(ih/2)*2"));
        if (audio) g_ptr_array_add(argv, g_strdup("--audio"));
        g_ptr_array_add(argv, g_strdup("-f"));
        g_ptr_array_add(argv, g_strdup(rec.path));
    } else {
        GdkMonitor *m = gdk_display_get_monitor_at_point(gdk_display_get_default(), box.x, box.y);
        int scale = m ? gdk_monitor_get_scale_factor(m) : 1;
        const char *display = g_getenv("DISPLAY");
        const char *args[] = {"-loglevel", "error", "-y", "-f", "x11grab", "-framerate", "30", "-draw_mouse", "1", NULL};
        for (int i = 0; args[i]; ++i) g_ptr_array_add(argv, g_strdup(args[i]));
        g_ptr_array_add(argv, g_strdup("-video_size"));
        g_ptr_array_add(argv, g_strdup_printf("%dx%d", (box.width * scale) & ~1, (box.height * scale) & ~1));
        g_ptr_array_add(argv, g_strdup("-i"));
        g_ptr_array_add(argv, g_strdup_printf("%s+%d,%d", display ? display : ":0", box.x * scale, box.y * scale));
        if (audio) {
            const char *a[] = {"-f", "pulse", "-i", "default", "-c:a", "aac", "-b:a", "128k", NULL};
            for (int i = 0; a[i]; ++i) g_ptr_array_add(argv, g_strdup(a[i]));
        }
        const char *v[] = {"-c:v", "libx264", "-preset", "veryfast", "-crf", "23", "-pix_fmt", "yuv420p",
                           "-movflags", "+faststart", NULL};
        for (int i = 0; v[i]; ++i) g_ptr_array_add(argv, g_strdup(v[i]));
        g_ptr_array_add(argv, g_strdup(rec.path));
    }
    g_ptr_array_add(argv, NULL);
    g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE);
    g_subprocess_launcher_set_stdout_file_path(l, "/dev/null");
    g_subprocess_launcher_set_stderr_file_path(l, rec.log);
    rec.process = g_subprocess_launcher_spawnv(l, (const gchar *const *)argv->pdata, error);
    g_ptr_array_unref(argv);
    if (!rec.process) {
        g_clear_pointer(&rec.path, g_free);
        g_clear_pointer(&rec.log, g_free);
        return false;
    }
    rec.app = app;
    g_application_hold(app);
    rec.started = g_get_monotonic_time();
    g_subprocess_wait_async(rec.process, NULL, finished, NULL);
    show_pill();
    return true;
}

void shot_record_stop(void) {
    if (!rec.process || rec.stopping) return;
    rec.stopping = true;
    if (rec.time) gtk_label_set_text(GTK_LABEL(rec.time), "Saving");
    /* Both recorders finish the file on an interrupt. */
    g_subprocess_send_signal(rec.process, SIGINT);
}
