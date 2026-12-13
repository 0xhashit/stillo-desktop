/* stillo-screenshot: Stillo's screenshot and screen recording tool.
 *
 *   stillo-screenshot [--ui]   the capture bar (Print, Super+Shift+S)
 *   stillo-screenshot --area   select a portion and capture it on release
 *   stillo-screenshot --screen the display under the pointer (Shift+Print)
 *   stillo-screenshot --window the focused window (Alt+Print)
 *   stillo-screenshot --record start a recording from the bar, or stop the running one
 *   stillo-screenshot --edit FILE
 *
 * One instance runs at a time: a second call is handed to it, so the same shortcut stops a recording. */
#include "shot.h"
#include <string.h>

#define SCHEMA "org.stillo.screenshot"

static GtkApplication *app;
static ShotCapture *pending;   /* frozen screens while the overlay is up */
static bool busy;              /* between a request and its result */

GSettings *shot_settings(void) {
    static GSettings *settings;
    static bool looked;
    if (!looked) {
        looked = true;
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, SCHEMA, TRUE) : NULL;
        if (schema) settings = g_settings_new_full(schema, NULL, NULL);
    }
    return settings;
}

int shot_setting_int(const char *key, int fallback) {
    return shot_settings() ? g_settings_get_int(shot_settings(), key) : fallback;
}

bool shot_setting_bool(const char *key, bool fallback) {
    return shot_settings() ? g_settings_get_boolean(shot_settings(), key) : fallback;
}

void shot_setting_set_int(const char *key, int value) {
    if (shot_settings()) g_settings_set_int(shot_settings(), key, value);
}

void shot_setting_set_bool(const char *key, bool value) {
    if (shot_settings()) g_settings_set_boolean(shot_settings(), key, value);
}

/* ---- Results ---- */

static void deliver(cairo_surface_t *image, GdkRectangle box) {
    g_autoptr(GError) error = NULL;
    g_autofree char *path = shot_save_png(image, &error);
    if (!path) {
        shot_notify("Screenshot failed", error->message);
        return;
    }
    if (shot_setting_bool("copy-to-clipboard", true)) shot_copy_image(G_APPLICATION(app), image, path);
    shot_play_sound("screen-capture");
    if (shot_setting_bool("show-thumbnail", true)) shot_thumbnail_show(G_APPLICATION(app), path, false, box);
    else shot_notify("Screenshot saved", path);
}

static void done_busy(void) {
    busy = false;
    g_application_release(G_APPLICATION(app));
}

typedef struct {
    ShotMode mode;
    GdkRectangle box;
    char *output;
    int remaining;
    GtkWidget *window, *label;
} Delayed;

static void act(ShotMode mode, GdkRectangle box, const char *output, ShotCapture *frozen) {
    if (shot_mode_records(mode)) {
        g_autoptr(GError) error = NULL;
        if (!shot_record_start(G_APPLICATION(app), box, output, shot_setting_bool("record-audio", false), &error))
            shot_notify("Screen recording failed", error->message);
        return;
    }
    ShotCapture *c = frozen;
    g_autoptr(GError) error = NULL;
    if (!c) c = shot_capture_take(shot_setting_bool("show-pointer", false), &error);
    if (!c) {
        shot_notify("Screenshot failed", error->message);
        return;
    }
    cairo_surface_t *image = shot_capture_crop(c, box);
    deliver(image, box);
    cairo_surface_destroy(image);
    if (c != frozen) shot_capture_free(c);
}

static gboolean run_delayed(gpointer data) {
    Delayed *d = data;
    act(d->mode, d->box, d->output, NULL);
    g_free(d->output);
    g_free(d);
    done_busy();
    return G_SOURCE_REMOVE;
}

static gboolean count_down(gpointer data) {
    Delayed *d = data;
    if (--d->remaining > 0) {
        char text[8];
        g_snprintf(text, sizeof(text), "%d", d->remaining);
        gtk_label_set_text(GTK_LABEL(d->label), text);
        return G_SOURCE_CONTINUE;
    }
    gtk_widget_destroy(d->window);
    /* Let the countdown leave the screen before it is captured. */
    g_timeout_add(250, run_delayed, d);
    return G_SOURCE_REMOVE;
}

static void chosen(ShotMode mode, GdkRectangle box, const char *output, gpointer data) {
    (void)data;
    ShotCapture *frozen = pending;
    pending = NULL;
    if (box.width <= 0 || box.height <= 0) {
        shot_capture_free(frozen);
        done_busy();
        return;
    }
    int timer = shot_setting_int("timer", 0);
    if (timer > 0) {
        shot_capture_free(frozen);
        Delayed *d = g_new0(Delayed, 1);
        d->mode = mode;
        d->box = box;
        d->output = g_strdup(output);
        d->remaining = timer;
        GdkMonitor *m = gdk_display_get_monitor_at_point(gdk_display_get_default(), box.x + box.width / 2, box.y + box.height / 2);
        d->window = shot_float_new(m, 0, 0, 0, 110, 90);
        char text[8];
        g_snprintf(text, sizeof(text), "%d", timer);
        d->label = gtk_label_new(text);
        gtk_style_context_add_class(gtk_widget_get_style_context(d->label), "fg-shot-countdown");
        shot_float_round(d->window, 22);
        gtk_container_add(GTK_CONTAINER(d->window), d->label);
        gtk_widget_show_all(d->window);
        g_timeout_add_seconds(1, count_down, d);
        return;
    }
    if (shot_mode_records(mode)) {
        shot_capture_free(frozen);
        Delayed *d = g_new0(Delayed, 1);
        d->mode = mode;
        d->box = box;
        d->output = g_strdup(output);
        g_timeout_add(200, run_delayed, d);  /* the overlay must be gone before recording starts */
        return;
    }
    act(mode, box, output, frozen);
    shot_capture_free(frozen);
    done_busy();
}

/* ---- Requests ---- */

typedef enum { REQ_UI, REQ_AREA, REQ_SCREEN, REQ_WINDOW, REQ_RECORD, REQ_EDIT } Request;

static void request(Request r, const char *file) {
    if (r == REQ_EDIT) {
        if (file) shot_editor_open(G_APPLICATION(app), file);
        return;
    }
    if (shot_recording()) {
        /* The capture and recording shortcuts stop a running recording, as the menu-bar button does on macOS. */
        if (r == REQ_UI || r == REQ_RECORD) shot_record_stop();
        return;
    }
    if (shot_overlay_active()) {
        if (r == REQ_UI || r == REQ_AREA || r == REQ_RECORD) shot_overlay_close(), chosen(0, (GdkRectangle){0}, NULL, NULL);
        return;
    }
    if (busy) return;
    busy = true;
    g_application_hold(G_APPLICATION(app));
    g_autoptr(GError) error = NULL;
    ShotCapture *c = shot_capture_take(shot_setting_bool("show-pointer", false), &error);
    if (!c) {
        shot_notify("Screenshot failed", error->message);
        done_busy();
        return;
    }
    if (r == REQ_SCREEN || r == REQ_WINDOW) {
        GdkRectangle box = {0};
        ShotScreen *s = shot_capture_screen_at(c, c->pointer_x, c->pointer_y);
        if (s) box = s->geo;
        if (r == REQ_WINDOW && c->windows->len) {
            ShotWindow *w = &g_array_index(c->windows, ShotWindow, 0);
            for (guint i = 0; i < c->windows->len; ++i)
                if (g_array_index(c->windows, ShotWindow, i).focused) w = &g_array_index(c->windows, ShotWindow, i);
            box = w->box;
            GdkRectangle all = ((ShotScreen *)c->screens->pdata[0])->geo;
            for (guint i = 1; i < c->screens->len; ++i)
                gdk_rectangle_union(&all, &((ShotScreen *)c->screens->pdata[i])->geo, &all);
            box = shot_rect_intersect(box, all);
        }
        act(r == REQ_WINDOW ? SHOT_MODE_WINDOW : SHOT_MODE_SCREEN, box, NULL, c);
        shot_capture_free(c);
        done_busy();
        return;
    }
    pending = c;
    ShotMode mode = r == REQ_AREA     ? SHOT_MODE_SELECTION
                    : r == REQ_RECORD ? SHOT_MODE_RECORD_SELECTION
                                      : (ShotMode)CLAMP(shot_setting_int("mode", SHOT_MODE_SELECTION), 0, 4);
    shot_overlay_open(c, mode, r != REQ_AREA, chosen, NULL);
}

static int command_line(GApplication *application, GApplicationCommandLine *cmd, gpointer data) {
    (void)application; (void)data;
    gint argc;
    g_auto(GStrv) argv = g_application_command_line_get_arguments(cmd, &argc);
    Request r = REQ_UI;
    const char *file = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--ui")) r = REQ_UI;
        else if (!strcmp(argv[i], "--area")) r = REQ_AREA;
        else if (!strcmp(argv[i], "--screen")) r = REQ_SCREEN;
        else if (!strcmp(argv[i], "--window")) r = REQ_WINDOW;
        else if (!strcmp(argv[i], "--record")) r = REQ_RECORD;
        else if (!strcmp(argv[i], "--edit") && i + 1 < argc) {
            r = REQ_EDIT;
            file = argv[++i];
        } else {
            g_application_command_line_printerr(cmd, "Usage: stillo-screenshot [--ui|--area|--screen|--window|--record|--edit FILE]\n");
            return 2;
        }
    }
    g_autofree char *absolute = NULL;
    if (file && !g_path_is_absolute(file)) {
        absolute = g_build_filename(g_application_command_line_get_cwd(cmd), file, NULL);
        file = absolute;
    }
    shot_load_css();
    request(r, file);
    return 0;
}

int main(int argc, char **argv) {
    g_set_prgname("org.stillo.Screenshot");
    g_set_application_name("Screenshot");
    app = gtk_application_new("org.stillo.Screenshot", G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app, "command-line", G_CALLBACK(command_line), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
