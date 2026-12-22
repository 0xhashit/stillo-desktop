/* Where a capture goes: a PNG in Pictures/Screenshots, the clipboard, and the floating thumbnail. */
#include "shot.h"
#include <glib/gstdio.h>
#include <gtk-layer-shell.h>
#include <math.h>

void shot_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

bool shot_composited(void) {
    return shot_is_wayland() || gdk_screen_is_composited(gdk_screen_get_default());
}

/* The material is the same dark, translucent glass in light and dark mode, as macOS's capture bar. */
static const char css[] =
    ".fg-shot-bar { background: rgba(36, 36, 40, 0.86); border-radius: 14px; padding: 6px 8px;"
    "  border: 1px solid rgba(255, 255, 255, 0.14); box-shadow: 0 10px 30px rgba(0, 0, 0, 0.45); }"
    ".fg-shot-bar button { color: #f2f2f2; background: transparent; border: none; box-shadow: none; text-shadow: none;"
    "  -gtk-icon-shadow: none; border-radius: 8px; min-height: 30px; padding: 3px 7px; }"
    ".fg-shot-bar button:hover { background: rgba(255, 255, 255, 0.12); }"
    ".fg-shot-bar button:checked { background: rgba(255, 255, 255, 0.24); }"
    ".fg-shot-bar button.fg-shot-close { border-radius: 99px; min-height: 22px; min-width: 22px; padding: 2px;"
    "  background: rgba(255, 255, 255, 0.14); }"
    ".fg-shot-bar button.fg-shot-close:hover { background: rgba(255, 255, 255, 0.26); }"
    ".fg-shot-bar button.fg-shot-text label { color: #f2f2f2; font-weight: 500; }"
    ".fg-shot-bar button.fg-shot-capture { background: @theme_selected_bg_color; color: @theme_selected_fg_color; font-weight: 600; padding: 3px 16px; }"
    ".fg-shot-bar button.fg-shot-capture:hover { background: shade(@theme_selected_bg_color, 1.08); }"
    ".fg-shot-bar button.fg-shot-capture:disabled { background: rgba(255, 255, 255, 0.12); color: rgba(255,255,255,0.4); }"
    ".fg-shot-bar separator { background: rgba(255, 255, 255, 0.18); min-width: 1px; }"
    ".fg-shot-section { font-weight: 600; opacity: 0.7; margin: 2px 0 2px 2px; }"
    ".fg-shot-pill { background: rgba(36, 36, 40, 0.9); color: white; border-radius: 99px; padding: 4px 6px 4px 12px;"
    "  border: 1px solid rgba(255, 255, 255, 0.14); }"
    ".fg-shot-pill label { color: white; font-weight: 600; font-feature-settings: 'tnum'; }"
    ".fg-shot-pill button { color: white; background: rgba(255, 255, 255, 0.14); border: none; box-shadow: none;"
    "  border-radius: 99px; min-height: 24px; min-width: 24px; padding: 0 8px; }"
    ".fg-shot-pill button:hover { background: rgba(255, 255, 255, 0.26); }"
    ".fg-shot-countdown { background: rgba(36, 36, 40, 0.9); color: white; border-radius: 22px; padding: 10px 26px;"
    "  font-size: 34px; font-weight: 600; font-feature-settings: 'tnum'; }"
    "window.fg-shot-float { background: transparent; }"
    ".fg-shot-editor .fg-shot-canvas { background: mix(@theme_bg_color, @theme_fg_color, 0.12); }"
    ".fg-shot-editor button.fg-shot-swatch { min-width: 18px; min-height: 18px; padding: 2px; border-radius: 99px; }"
    ".fg-shot-editor entry.fg-shot-text-entry { background: rgba(255,255,255,0.92); color: black; min-height: 0;"
    "  border-radius: 4px; padding: 1px 4px; }";

void shot_load_css(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    GtkCssProvider *p = gtk_css_provider_new();
    gtk_css_provider_load_from_data(p, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(p),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);
}

GdkPixbuf *shot_pixbuf_from_surface(cairo_surface_t *s) {
    return gdk_pixbuf_get_from_surface(s, 0, 0, cairo_image_surface_get_width(s), cairo_image_surface_get_height(s));
}

/* ---- Files ---- */

static char *unique_path(const char *dir, const char *stem, const char *ext) {
    char *path = g_strdup_printf("%s/%s.%s", dir, stem, ext);
    for (int n = 2; g_file_test(path, G_FILE_TEST_EXISTS); ++n) {
        g_free(path);
        path = g_strdup_printf("%s/%s (%d).%s", dir, stem, n, ext);
    }
    return path;
}

char *shot_save_png(cairo_surface_t *image, GError **error) {
    const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    g_autofree char *dir = pictures ? g_build_filename(pictures, "Screenshots", NULL)
                                    : g_build_filename(g_get_home_dir(), "Pictures", "Screenshots", NULL);
    if (g_mkdir_with_parents(dir, 0755) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not create %s.", dir);
        return NULL;
    }
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *stem = g_date_time_format(now, "Screenshot %Y-%m-%d at %H.%M.%S");
    char *path = unique_path(dir, stem, "png");
    cairo_status_t status = cairo_surface_write_to_png(image, path);
    if (status != CAIRO_STATUS_SUCCESS) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not save the screenshot: %s",
                    cairo_status_to_string(status));
        g_free(path);
        return NULL;
    }
    return path;
}

/* ---- Clipboard ---- */

typedef struct {
    GApplication *app;
    GBytes *png;
    char *uri;
} Clip;

static void clip_get(GtkClipboard *cb, GtkSelectionData *sel, guint info, gpointer data) {
    (void)cb;
    Clip *clip = data;
    if (info == 1) {
        gchar *uris[] = {clip->uri, NULL};
        gtk_selection_data_set_uris(sel, uris);
        return;
    }
    gsize n;
    const guchar *bytes = g_bytes_get_data(clip->png, &n);
    gtk_selection_data_set(sel, gdk_atom_intern_static_string("image/png"), 8, bytes, (gint)n);
}

static void clip_clear(GtkClipboard *cb, gpointer data) {
    (void)cb;
    Clip *clip = data;
    g_application_release(clip->app);
    g_bytes_unref(clip->png);
    g_free(clip->uri);
    g_free(clip);
}

void shot_copy_image(GApplication *app, cairo_surface_t *image, const char *path) {
    (void)image;
    g_autofree char *wl_copy = shot_is_wayland() ? g_find_program_in_path("wl-copy") : NULL;
    if (wl_copy) {
        /* wl-copy keeps serving the clipboard after we exit, and needs no focused window to take it. */
        g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                                                     G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        g_subprocess_launcher_set_stdin_file_path(l, path);
        g_autoptr(GError) error = NULL;
        g_autoptr(GSubprocess) p = g_subprocess_launcher_spawn(l, &error, wl_copy, "--type", "image/png", NULL);
        if (p) return;
        g_warning("wl-copy: %s", error->message);
    }
    gchar *contents = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &contents, &length, NULL)) return;
    Clip *clip = g_new0(Clip, 1);
    clip->app = app;
    clip->png = g_bytes_new_take(contents, length);
    clip->uri = g_filename_to_uri(path, NULL, NULL);
    static const GtkTargetEntry targets[] = {{"image/png", 0, 0}, {"text/uri-list", 0, 1}};
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    g_application_hold(app);  /* the clipboard lives in this process until someone else copies */
    if (!gtk_clipboard_set_with_data(cb, targets, G_N_ELEMENTS(targets), clip_get, clip_clear, clip)) {
        clip_clear(cb, clip);
        return;
    }
    gtk_clipboard_set_can_store(cb, targets, 1);
}

/* ---- Desktop services ---- */

void shot_play_sound(const char *id) {
    g_autofree char *player = g_find_program_in_path("canberra-gtk-play");
    if (!player) return;
    char *argv[] = {player, "-i", (char *)id, "-d", "Screenshot", NULL};
    g_spawn_async(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
}

void shot_notify(const char *summary, const char *body) {
    g_printerr("stillo-screenshot: %s%s%s\n", summary, body ? ": " : "", body ? body : "");
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("org.stillo.Screenshot"));
    g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", "Notify",
        g_variant_new("(susss@asa{sv}i)", "Screenshot", 0u, "org.stillo.Screenshot", summary, body ? body : "",
                      g_variant_new_strv(NULL, 0), &hints, -1),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    /* The tool often exits right after a failure: send the message before it goes. */
    g_dbus_connection_flush_sync(bus, NULL, NULL);
    g_object_unref(bus);
}

void shot_reveal(const char *path) {
    g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    const char *uris[] = {uri, NULL};
    g_autoptr(GVariant) reply = bus ? g_dbus_connection_call_sync(bus, "org.freedesktop.FileManager1",
        "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems",
        g_variant_new("(^ass)", uris, ""), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL) : NULL;
    if (bus) g_object_unref(bus);
    if (reply) return;
    g_autofree char *dir = g_path_get_dirname(path);
    g_autofree char *dir_uri = g_filename_to_uri(dir, NULL, NULL);
    g_app_info_launch_default_for_uri(dir_uri, NULL, NULL);
}

/* ---- Floating windows ---- */

typedef struct {
    GdkMonitor *monitor;
    unsigned edges;
    int mx, my, w, h;
} Float;

static void float_position(GtkWidget *win, int dx) {
    Float *f = g_object_get_data(G_OBJECT(win), "fg-float");
    if (shot_is_wayland()) {
        /* A layer surface stays where it is: a surface moved off screen gets no frame events, so it would never
         * be drawn. The thumbnail slides its contents inside the surface instead. */
        (void)dx;
        return;
    }
    GdkRectangle wa;
    gdk_monitor_get_workarea(f->monitor, &wa);
    int x = f->edges & SHOT_FLOAT_RIGHT  ? wa.x + wa.width - f->mx - f->w
            : f->edges & SHOT_FLOAT_LEFT ? wa.x + f->mx
                                          : wa.x + (wa.width - f->w) / 2;
    int y = f->edges & SHOT_FLOAT_BOTTOM ? wa.y + wa.height - f->my - f->h
            : f->edges & SHOT_FLOAT_TOP  ? wa.y + f->my
                                          : wa.y + (wa.height - f->h) / 2;
    gtk_window_move(GTK_WINDOW(win), x + dx, y);
}

/* Without a compositor on Xorg the corners of a rounded window would be black: cut the window to shape. */
static void float_shape(GtkWidget *win, GdkRectangle *alloc, gpointer data) {
    (void)data;
    double radius = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(win), "fg-float-radius"));
    if (radius <= 0 || shot_composited()) return;
    cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A1, alloc->width, alloc->height);
    cairo_t *cr = cairo_create(mask);
    shot_rounded_rect(cr, 0, 0, alloc->width, alloc->height, radius);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_region_t *region = gdk_cairo_region_create_from_surface(mask);
    gtk_widget_shape_combine_region(win, region);
    cairo_region_destroy(region);
    cairo_surface_destroy(mask);
}

void shot_float_round(GtkWidget *win, int radius) {
    g_object_set_data(G_OBJECT(win), "fg-float-radius", GINT_TO_POINTER(radius));
    g_signal_connect(win, "size-allocate", G_CALLBACK(float_shape), NULL);
}

void shot_float_slide(GtkWidget *win, int dx) {
    float_position(win, dx);
}

GtkWidget *shot_float_new(GdkMonitor *monitor, unsigned edges, int mx, int my, int width, int height) {
    bool wayland = shot_is_wayland();
    GtkWidget *win = gtk_window_new(wayland ? GTK_WINDOW_TOPLEVEL : GTK_WINDOW_POPUP);
    Float *f = g_new0(Float, 1);
    f->monitor = monitor ? monitor : gdk_display_get_primary_monitor(gdk_display_get_default());
    if (!f->monitor) f->monitor = gdk_display_get_monitor(gdk_display_get_default(), 0);
    f->edges = edges;
    f->mx = mx;
    f->my = my;
    f->w = width;
    f->h = height;
    g_object_set_data_full(G_OBJECT(win), "fg-float", f, g_free);
    gtk_style_context_add_class(gtk_widget_get_style_context(win), "fg-shot-float");
    gtk_window_set_title(GTK_WINDOW(win), "Screenshot");
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    GdkVisual *rgba = gdk_screen_get_rgba_visual(gdk_screen_get_default());
    if (rgba && shot_composited()) gtk_widget_set_visual(win, rgba);
    gtk_widget_set_app_paintable(win, TRUE);
    gtk_widget_set_size_request(win, width, height);
    if (wayland) {
        gtk_layer_init_for_window(GTK_WINDOW(win));
        gtk_layer_set_namespace(GTK_WINDOW(win), "stillo-screenshot-float");
        gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_monitor(GTK_WINDOW(win), f->monitor);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, edges & SHOT_FLOAT_TOP);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, edges & SHOT_FLOAT_BOTTOM);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, edges & SHOT_FLOAT_LEFT);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, edges & SHOT_FLOAT_RIGHT);
        gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, my);
        gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, my);
        gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, mx);
        gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, mx);
    } else {
        gtk_window_set_keep_above(GTK_WINDOW(win), TRUE);
        gtk_window_set_type_hint(GTK_WINDOW(win), GDK_WINDOW_TYPE_HINT_NOTIFICATION);
        gtk_window_set_accept_focus(GTK_WINDOW(win), FALSE);
        gtk_window_set_skip_taskbar_hint(GTK_WINDOW(win), TRUE);
        float_position(win, 0);
    }
    return win;
}

/* ---- The floating thumbnail ---- */

#define THUMB_MAX_W 220
#define THUMB_MAX_H 150
#define THUMB_PAD 14   /* room for the shadow */
#define THUMB_STAY_MS 5000

typedef struct {
    GApplication *app;
    GtkWidget *window, *area;
    GdkPixbuf *pixbuf;
    char *path;
    bool video, hovered, leaving, dragged, dying;
    int w, h;          /* the picture */
    gint64 start;      /* animation start */
    guint tick, timeout;
    double offset;     /* slide, pixels to the right */
} Thumb;

static Thumb *current_thumb;

static gboolean thumb_free(gpointer data) {
    Thumb *t = data;
    if (t->pixbuf) g_object_unref(t->pixbuf);
    g_free(t->path);
    g_application_release(t->app);
    g_free(t);
    return G_SOURCE_REMOVE;
}

/* Every way out ends here, once; the memory goes on idle, after the signal that led here returns. */
static void thumb_destroy(Thumb *t) {
    if (t->dying) return;
    t->dying = true;
    if (current_thumb == t) current_thumb = NULL;
    if (t->timeout) g_source_remove(t->timeout);
    if (t->tick) g_source_remove(t->tick);
    t->tick = t->timeout = 0;
    gtk_widget_destroy(t->window);
    g_idle_add(thumb_free, t);
}

static gboolean thumb_destroy_later(gpointer data) {
    thumb_destroy(data);
    return G_SOURCE_REMOVE;
}

static double ease_out(double x) {
    return 1 - pow(1 - x, 3);
}

/* A timer, not a tick callback: a compositor sends no frame events to a surface that is still off screen. */
static gboolean thumb_tick(gpointer data) {
    Thumb *t = data;
    double p = MIN(1.0, (g_get_monotonic_time() - t->start) / 280000.0);
    double travel = t->w + THUMB_PAD * 2 + 24;
    t->offset = t->leaving ? travel * (p * p) : travel * (1 - ease_out(p));
    shot_float_slide(t->window, (int)lround(t->offset));
    gtk_widget_queue_draw(t->area);
    if (p < 1) return G_SOURCE_CONTINUE;
    t->tick = 0;
    if (t->leaving) g_idle_add(thumb_destroy_later, t);
    return G_SOURCE_REMOVE;
}

static void thumb_animate(Thumb *t, bool leaving) {
    if (t->leaving && leaving) return;
    t->leaving = leaving;
    if (t->timeout) {
        g_source_remove(t->timeout);
        t->timeout = 0;
    }
    gboolean motion = TRUE;
    g_object_get(gtk_settings_get_default(), "gtk-enable-animations", &motion, NULL);
    if (!motion) {
        if (leaving) thumb_destroy(t);
        return;
    }
    t->start = g_get_monotonic_time();
    if (!t->tick) t->tick = g_timeout_add(16, thumb_tick, t);
}

static void thumb_dismiss(Thumb *t) {
    thumb_animate(t, true);
}

static gboolean thumb_expired(gpointer data) {
    Thumb *t = data;
    t->timeout = 0;
    if (!t->hovered) thumb_dismiss(t);
    return G_SOURCE_REMOVE;
}

static void thumb_restart_timer(Thumb *t) {
    if (t->timeout) g_source_remove(t->timeout);
    t->timeout = g_timeout_add(THUMB_STAY_MS, thumb_expired, t);
}

static gboolean thumb_draw(GtkWidget *area, cairo_t *cr, Thumb *t) {
    (void)area;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    if (shot_is_wayland()) cairo_translate(cr, t->offset, 0);
    double x = THUMB_PAD, y = THUMB_PAD, r = 8;
    if (shot_composited())
        for (int i = 6; i >= 1; --i) {  /* a soft shadow */
            shot_rounded_rect(cr, x - i, y - i + 3, t->w + 2 * i, t->h + 2 * i, r + i);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.035);
            cairo_fill(cr);
        }
    cairo_save(cr);
    shot_rounded_rect(cr, x, y, t->w, t->h, r);
    cairo_clip(cr);
    if (t->pixbuf) {
        double s = MIN((double)t->w / gdk_pixbuf_get_width(t->pixbuf), (double)t->h / gdk_pixbuf_get_height(t->pixbuf));
        cairo_translate(cr, x + (t->w - gdk_pixbuf_get_width(t->pixbuf) * s) / 2, y + (t->h - gdk_pixbuf_get_height(t->pixbuf) * s) / 2);
        cairo_scale(cr, s, s);
        gdk_cairo_set_source_pixbuf(cr, t->pixbuf, 0, 0);
        cairo_paint(cr);
    } else {
        cairo_set_source_rgb(cr, 0.15, 0.15, 0.17);
        cairo_paint(cr);
    }
    cairo_restore(cr);
    if (t->video) {  /* a play badge */
        double cx = x + t->w / 2., cy = y + t->h / 2.;
        cairo_arc(cr, cx, cy, 20, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
        cairo_fill(cr);
        cairo_move_to(cr, cx - 6, cy - 10);
        cairo_line_to(cr, cx + 11, cy);
        cairo_line_to(cr, cx - 6, cy + 10);
        cairo_close_path(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_fill(cr);
    }
    shot_rounded_rect(cr, x + 0.5, y + 0.5, t->w - 1, t->h - 1, r);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    if (t->hovered) {  /* the close button, top left */
        cairo_arc(cr, x + 12, y + 12, 9, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, 0.1, 0.1, 0.1, 0.8);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_set_line_width(cr, 1.6);
        cairo_move_to(cr, x + 8.5, y + 8.5);
        cairo_line_to(cr, x + 15.5, y + 15.5);
        cairo_move_to(cr, x + 15.5, y + 8.5);
        cairo_line_to(cr, x + 8.5, y + 15.5);
        cairo_stroke(cr);
    }
    return TRUE;
}

static void thumb_open(Thumb *t) {
    if (t->video) {
        g_autofree char *uri = g_filename_to_uri(t->path, NULL, NULL);
        g_app_info_launch_default_for_uri(uri, NULL, NULL);
    } else {
        shot_editor_open(t->app, t->path);
    }
    thumb_destroy(t);
}

static void menu_open(GtkMenuItem *i, Thumb *t) { (void)i; thumb_open(t); }
static void menu_reveal(GtkMenuItem *i, Thumb *t) { (void)i; shot_reveal(t->path); thumb_dismiss(t); }
static void menu_copy(GtkMenuItem *i, Thumb *t) {
    (void)i;
    shot_copy_image(t->app, NULL, t->path);
    thumb_dismiss(t);
}
static void menu_delete(GtkMenuItem *i, Thumb *t) {
    (void)i;
    g_autoptr(GFile) f = g_file_new_for_path(t->path);
    g_file_trash(f, NULL, NULL);
    thumb_dismiss(t);
}
static void menu_close(GtkMenuItem *i, Thumb *t) { (void)i; thumb_dismiss(t); }

static void menu_item(GtkWidget *menu, const char *label, GCallback cb, Thumb *t) {
    GtkWidget *item = gtk_menu_item_new_with_label(label);
    g_signal_connect(item, "activate", cb, t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
}

static void menu_done(GtkMenuShell *m, Thumb *t) {
    (void)m;
    t->hovered = false;
    if (!t->leaving) thumb_restart_timer(t);
}

static gboolean thumb_press(GtkWidget *w, GdkEventButton *e, Thumb *t) {
    (void)w;
    if (e->type != GDK_BUTTON_PRESS || e->button != 3) return FALSE;
    GtkWidget *menu = gtk_menu_new();
    menu_item(menu, t->video ? "Open" : "Open in Markup", G_CALLBACK(menu_open), t);
    menu_item(menu, "Show in Folder", G_CALLBACK(menu_reveal), t);
    if (!t->video) menu_item(menu, "Copy", G_CALLBACK(menu_copy), t);
    menu_item(menu, "Move to Trash", G_CALLBACK(menu_delete), t);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    menu_item(menu, "Close", G_CALLBACK(menu_close), t);
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), t->area, NULL);
    g_signal_connect(menu, "deactivate", G_CALLBACK(menu_done), t);
    if (t->timeout) {
        g_source_remove(t->timeout);
        t->timeout = 0;
    }
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)e);
    return TRUE;
}

static gboolean thumb_release(GtkWidget *w, GdkEventButton *e, Thumb *t) {
    (void)w;
    if (e->button != 1 || t->dragged || t->leaving) return FALSE;
    if (e->x >= THUMB_PAD && e->x <= THUMB_PAD + 24 && e->y >= THUMB_PAD && e->y <= THUMB_PAD + 24) thumb_dismiss(t);
    else thumb_open(t);
    return TRUE;
}

static gboolean thumb_crossing(GtkWidget *w, GdkEventCrossing *e, Thumb *t) {
    (void)w;
    if (e->detail == GDK_NOTIFY_INFERIOR) return FALSE;
    t->hovered = e->type == GDK_ENTER_NOTIFY;
    if (!t->hovered && !t->leaving && !t->dragged) thumb_restart_timer(t);
    gtk_widget_queue_draw(t->area);
    return FALSE;
}

static void thumb_drag_begin(GtkWidget *w, GdkDragContext *ctx, Thumb *t) {
    (void)w;
    t->dragged = true;
    if (t->pixbuf) {
        double s = MIN(160.0 / gdk_pixbuf_get_width(t->pixbuf), 110.0 / gdk_pixbuf_get_height(t->pixbuf));
        g_autoptr(GdkPixbuf) icon = gdk_pixbuf_scale_simple(t->pixbuf, MAX(1, (int)(gdk_pixbuf_get_width(t->pixbuf) * s)),
                                                            MAX(1, (int)(gdk_pixbuf_get_height(t->pixbuf) * s)),
                                                            GDK_INTERP_BILINEAR);
        gtk_drag_set_icon_pixbuf(ctx, icon, gdk_pixbuf_get_width(icon) / 2, gdk_pixbuf_get_height(icon) / 2);
    }
    gtk_widget_hide(t->window);
}

static void thumb_drag_get(GtkWidget *w, GdkDragContext *ctx, GtkSelectionData *sel, guint info, guint time, Thumb *t) {
    (void)w; (void)ctx; (void)time;
    if (info == 0) {
        g_autofree char *uri = g_filename_to_uri(t->path, NULL, NULL);
        gchar *uris[] = {uri, NULL};
        gtk_selection_data_set_uris(sel, uris);
    } else {
        gchar *contents = NULL;
        gsize n = 0;
        if (g_file_get_contents(t->path, &contents, &n, NULL))
            gtk_selection_data_set(sel, gtk_selection_data_get_target(sel), 8, (const guchar *)contents, (gint)n);
        g_free(contents);
    }
}

static void thumb_drag_end(GtkWidget *w, GdkDragContext *ctx, Thumb *t) {
    (void)w; (void)ctx;
    thumb_destroy(t);
}

void shot_thumbnail_show(GApplication *app, const char *path, bool video, GdkRectangle near) {
    if (current_thumb) thumb_destroy(current_thumb);
    Thumb *t = g_new0(Thumb, 1);
    t->app = app;
    t->path = g_strdup(path);
    t->video = video;
    g_application_hold(app);
    if (video) {
        /* A frame from the recording, if ffmpeg is there to pull one out. */
        g_autofree char *ffmpeg = g_find_program_in_path("ffmpeg");
        g_autofree char *frame = g_build_filename(g_get_user_runtime_dir(), "stillo-screencast-frame.png", NULL);
        char *argv[] = {ffmpeg, "-loglevel", "error", "-y", "-i", (char *)path, "-frames:v", "1", frame, NULL};
        if (ffmpeg && g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                                   NULL, NULL, NULL, NULL))
            t->pixbuf = gdk_pixbuf_new_from_file(frame, NULL);
        g_unlink(frame);
    } else {
        t->pixbuf = gdk_pixbuf_new_from_file(path, NULL);
    }
    double pw = t->pixbuf ? gdk_pixbuf_get_width(t->pixbuf) : 16, ph = t->pixbuf ? gdk_pixbuf_get_height(t->pixbuf) : 10;
    double s = MIN(THUMB_MAX_W / pw, THUMB_MAX_H / ph);
    t->w = MAX(60, (int)lround(pw * s));
    t->h = MAX(40, (int)lround(ph * s));
    GdkDisplay *display = gdk_display_get_default();
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(display, near.x + near.width / 2, near.y + near.height / 2);
    int width = t->w + 2 * THUMB_PAD, height = t->h + 2 * THUMB_PAD;
    t->window = shot_float_new(monitor, SHOT_FLOAT_BOTTOM | SHOT_FLOAT_RIGHT, 10, 10, width, height);
    t->area = gtk_drawing_area_new();
    gtk_widget_add_events(t->area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_ENTER_NOTIFY_MASK |
                                   GDK_LEAVE_NOTIFY_MASK | GDK_POINTER_MOTION_MASK);
    g_signal_connect(t->area, "draw", G_CALLBACK(thumb_draw), t);
    g_signal_connect(t->area, "button-press-event", G_CALLBACK(thumb_press), t);
    g_signal_connect(t->area, "button-release-event", G_CALLBACK(thumb_release), t);
    g_signal_connect(t->area, "enter-notify-event", G_CALLBACK(thumb_crossing), t);
    g_signal_connect(t->area, "leave-notify-event", G_CALLBACK(thumb_crossing), t);
    static const GtkTargetEntry targets[] = {{"text/uri-list", 0, 0}, {"image/png", 0, 1}, {"video/mp4", 0, 2}};
    gtk_drag_source_set(t->area, GDK_BUTTON1_MASK, targets, video ? 1 : 2, GDK_ACTION_COPY);
    if (video) gtk_drag_source_add_uri_targets(t->area);
    g_signal_connect(t->area, "drag-begin", G_CALLBACK(thumb_drag_begin), t);
    g_signal_connect(t->area, "drag-data-get", G_CALLBACK(thumb_drag_get), t);
    g_signal_connect(t->area, "drag-end", G_CALLBACK(thumb_drag_end), t);
    gtk_container_add(GTK_CONTAINER(t->window), t->area);
    if (!shot_composited()) {
        /* No compositor on Xorg: cut the window to the picture's rounded shape instead. */
        cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A1, width, height);
        cairo_t *cr = cairo_create(mask);
        shot_rounded_rect(cr, THUMB_PAD, THUMB_PAD, t->w, t->h, 8);
        cairo_fill(cr);
        cairo_destroy(cr);
        cairo_region_t *region = gdk_cairo_region_create_from_surface(mask);
        gtk_widget_shape_combine_region(t->window, region);
        cairo_region_destroy(region);
        cairo_surface_destroy(mask);
    }
    current_thumb = t;
    t->offset = width + 24;
    shot_float_slide(t->window, (int)t->offset);
    gtk_widget_show_all(t->window);
    thumb_animate(t, false);
    if (!t->tick) {
        t->offset = 0;
        shot_float_slide(t->window, 0);
    }
    thumb_restart_timer(t);
}
