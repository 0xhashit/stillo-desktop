#include "../core/appearance.h"
#include "../motion/animation.h"
#include "shell.h"
#include "profiles.h"
#include "profile-links.h"
#include "background.h"
#include "dynamic.h"
#include "tasks.h"

#include <gdk/gdkx.h>
#include <gtk-layer-shell.h>
#include <math.h>

#if STILLO_UBUNTU_THEME
#define STILLO_MARK STILLO_DATA_DIR "/../icons/hicolor/scalable/apps/stillo.svg"
#else
#define STILLO_MARK STILLO_DATA_DIR "/logo.png"
#endif

typedef struct {
    GdkMonitor *monitor;
    GtkWidget *background;
    GtkWidget *bar;
    FgDock *dock;
    GtkWidget *clock;
    GtkWidget *brand_icon, *brand_name; /* top left: the focused app, or Stillo on the empty desktop */
    gulong geometry_signal;
    cairo_surface_t *painted; /* the background at the display's size, redrawn when it or the choice changes */
    char *state;              /* what painted shows: a file, or a dynamic wallpaper's pictures and blend */
    cairo_surface_t *fading;  /* the previous background, fading out above the new one */
    cairo_surface_t *blurred; /* a small, softened copy of painted for the Xorg overview backdrop */
    cairo_surface_t *frosted; /* a lightly softened copy of painted, behind the desktop widgets' glass */
    double fade_progress;
    guint fade_tick;
} Output;

static GPtrArray *outputs;
static GSettings *background_settings;
static GSettings *appearance_settings;
static gboolean light;
static gboolean x11, xwayland_ready;
static guint clock_timer;
static const int bar_height = 36;

/* Colors come from the Stillo GTK theme (data/themes/gtk.css.in). The shell switches between its light and
 * dark variants, so the bar, dock and library follow the palette without their own light rules. */
static const char stylesheet[] =
    "window.fg-surface {background:transparent; color:@stillo_ink;}"
    ".fg-bar {background:alpha(@stillo_bg,0.92); padding:0 12px;}"
    ".fg-dock {background:alpha(@stillo_bg,0.88); border:1px solid @stillo_line;"
    " border-radius:17px; padding:4px; box-shadow:0 1px 0 alpha(white,0.04) inset;}"
    ".fg-surface button {background:none; border:none; box-shadow:none; color:inherit;"
    " text-shadow:none; border-radius:8px; padding:2px 6px; min-height:0; min-width:0;}"
    ".fg-surface button:hover, .fg-surface button:focus {background:alpha(@stillo_ink,0.10);}"
    ".fg-brand {font-weight:bold; font-size:14px;}"
    ".fg-clock {font-weight:600; font-size:13px;}"
    ".fg-dock button {padding:5px; min-width:32px; min-height:32px; border-radius:11px;}"
    ".fg-dock separator {background:alpha(@stillo_ink,0.22);margin:7px 3px;}"
    /* The library: a frosted panel over the overview's blurred wallpaper, Spotlight-like search, and an
     * icon grid without boxes (Launchpad). Previews on Xorg float with a soft shadow like the Wayland ones. */
    ".fg-launcher {background:alpha(@stillo_bg,0.80);"
    "color:@stillo_ink;border:1px solid alpha(@stillo_ink,0.10);border-radius:24px;padding:22px 22px 18px;"
    "box-shadow:inset 0 1px 0 alpha(white,0.05);}"
    ".fg-light .fg-launcher {background:alpha(@stillo_bg,0.84);border-color:alpha(black,0.08);}"
    ".fg-launcher list,.fg-launcher row,.fg-launcher flowbox,.fg-window-grid {background:transparent;color:inherit;padding:0;}"
    ".fg-launcher row {padding:7px 9px;border-radius:9px;}"
    ".fg-launcher row:hover {background:alpha(@stillo_ink,0.08);}"
    ".fg-launcher row:selected {background:@stillo_accent;color:@stillo_on_accent;}"
    ".fg-launcher entry.search {min-height:40px;border-radius:12px;padding:0 12px;font-size:15px;"
    "background:alpha(@stillo_ink,0.08);color:@stillo_ink;border:1px solid transparent;box-shadow:none;"
    "caret-color:@stillo_accent;}"
    ".fg-launcher entry.search image {color:alpha(@stillo_ink,0.55);}"
    ".fg-launcher entry.search:focus {background:alpha(@stillo_ink,0.10);border-color:alpha(@stillo_accent,0.9);"
    "box-shadow:0 0 0 3px alpha(@stillo_accent,0.32);}"
    ".fg-search-hint {font-size:15px;color:alpha(@stillo_ink,0.45);}"
    ".fg-section-title {font-size:12px;font-weight:600;color:@stillo_muted;letter-spacing:0.2px;}"
    ".fg-library-title,.fg-window-section {font-size:22px;font-weight:700;letter-spacing:-0.5px;color:@stillo_ink;}"
    ".fg-window-section {color:white;text-shadow:0 1px 3px rgba(0,0,0,0.55);}"
    ".fg-secondary {font-size:12px;color:@stillo_muted;}"
    ".fg-library-close {min-width:28px;min-height:28px;border-radius:16px;background:alpha(@stillo_ink,0.08);}"
    ".fg-surface .fg-library-close:hover,.fg-surface .fg-library-close:focus {background:alpha(@stillo_ink,0.16);}"
    ".fg-app-tile {min-height:76px;padding:8px 2px 6px;border:1px solid transparent;border-radius:14px;color:inherit;"
    "transition:background-color 120ms ease-out;}"
    ".fg-daily-app {background:transparent;border-color:transparent;}"
    ".fg-app-tile:hover,.fg-app-tile:selected {background:alpha(@stillo_ink,0.08);border-color:transparent;color:inherit;}"
    ".fg-app-tile:active {background:alpha(@stillo_ink,0.14);}"
    ".fg-app-tile:focus,.fg-surface button.fg-preview:focus {border-color:@stillo_accent;outline:none;"
    "box-shadow:0 0 0 3px alpha(@stillo_accent,0.3);}"
    ".fg-app-tile label {font-size:12px;font-weight:500;}"
    ".fg-window-grid flowboxchild {padding:0;background:transparent;}"
    "scrolledwindow.fg-drop-target {background:alpha(@stillo_accent,0.14);border-radius:18px;}"
    ".fg-surface button.fg-preview {background:transparent;color:white;border:none;"
    "border-radius:16px;padding:4px;box-shadow:none;}"
    ".fg-surface button.fg-preview:hover {background:transparent;}"
    ".fg-surface button.fg-preview:focus {border:none;box-shadow:none;}"
    ".fg-workspace-label {font-size:12px;font-weight:500;color:white;text-shadow:0 1px 2px rgba(0,0,0,0.6);}"
    ".fg-preview-title {font-size:13px;font-weight:500;color:@stillo_ink;background:alpha(@stillo_bg,0.74);"
    "border-radius:999px;padding:4px 11px 4px 8px;border:1px solid alpha(@stillo_ink,0.10);}"
    ".fg-preview:hover .fg-preview-title,.fg-preview:focus .fg-preview-title {background:@stillo_accent;"
    "color:@stillo_on_accent;border-color:@stillo_accent;}"
    ".fg-error {color:@stillo_danger;}";

static void style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

gboolean fg_shell_launch(GAppInfo *app, GtkWidget *from) {
    GdkAppLaunchContext *context = gdk_display_get_app_launch_context(gtk_widget_get_display(from));
    gdk_app_launch_context_set_timestamp(context, gtk_get_current_event_time());
    GError *error = NULL;
    gboolean launched = g_app_info_launch(app, NULL, G_APP_LAUNCH_CONTEXT(context), &error);
    if (!launched) {
        GtkWidget *parent = gtk_widget_get_toplevel(from);
        GtkWidget *dialog = gtk_message_dialog_new(GTK_IS_WINDOW(parent) ? GTK_WINDOW(parent) : NULL,
            GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
            "Could not open %s", g_app_info_get_display_name(app));
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", error->message);
        g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
        gtk_widget_show(dialog);
        g_clear_error(&error);
    }
    g_object_unref(context);
    return launched;
}

static GtkWidget *icon_button(const char *label, GtkWidget *child) {
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_container_add(GTK_CONTAINER(button), child);
    gtk_widget_set_tooltip_text(button, label);
    atk_object_set_name(gtk_widget_get_accessible(button), label);
    return button;
}

static GtkWidget *icon_by_name(const char *name, int size) {
    GtkWidget *image = gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    return image;
}

static void toggle_launcher(GtkButton *button, gpointer data) {
    (void)button;
    fg_launcher_toggle(data);
}

static gboolean has_data(const char *base, const char *name, const char *file) {
    const char *const *dirs = g_get_system_data_dirs();
    for (size_t i = 0; dirs[i]; i++) {
        char *path = g_build_filename(dirs[i], base, name, file, NULL);
        gboolean present = g_file_test(path, G_FILE_TEST_IS_REGULAR);
        g_free(path);
        if (present) return TRUE;
    }
    return FALSE;
}

static void publish_preference(const char *key, const char *value) {
    char *old = g_settings_get_string(appearance_settings, key);
    if (!g_str_equal(old, value)) g_settings_set_string(appearance_settings, key, value);
    g_free(old);
}

static void publish_toolkit_settings(void) {
    if ((!x11 && !xwayland_ready) || !fg_stillo_session())
        return;
    g_autofree char *theme = NULL, *icons = NULL, *buttons = NULL;
    gboolean motion;
    g_object_get(gtk_settings_get_default(), "gtk-theme-name", &theme, "gtk-icon-theme-name", &icons,
                 "gtk-enable-animations", &motion, "gtk-decoration-layout", &buttons, NULL);
    fg_xsettings_publish(theme, icons, buttons, motion);
}

static void buttons_changed(GSettings *preferences, const char *key, gpointer unused) {
    (void)unused;
    g_autofree char *layout = g_settings_get_string(preferences, key);
    g_object_set(gtk_settings_get_default(), "gtk-decoration-layout", layout, NULL);
    publish_toolkit_settings();
}

static void motion_changed(GSettings *preferences, const char *key, gpointer unused) {
    (void)unused;
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations",
                 g_settings_get_boolean(preferences, key), NULL);
    publish_toolkit_settings();
}

static char *interface_string(GSettings *preferences, const char *key) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(preferences, "settings-schema", &schema, NULL);
    return g_settings_schema_has_key(schema, key) ? g_settings_get_string(preferences, key) : NULL;
}

/* The interface font and its rendering, for this process and for X11 clients through XSETTINGS. */
static void font_changed(GSettings *preferences, const char *key, gpointer unused) {
    (void)key;
    (void)unused;
    g_autofree char *font = interface_string(preferences, "font-name");
    g_autofree char *smoothing = interface_string(preferences, "font-antialiasing");
    g_autofree char *hint = interface_string(preferences, "font-hinting");
    g_autofree char *order = interface_string(preferences, "font-rgba-order");
    GtkSettings *gtk = gtk_settings_get_default();
    if (font && *font) g_object_set(gtk, "gtk-font-name", font, NULL);
    if (smoothing) {
        g_object_set(gtk, "gtk-xft-antialias", !g_str_equal(smoothing, "none"), "gtk-xft-rgba",
                     g_str_equal(smoothing, "rgba") && order ? order : "none", NULL);
    }
    if (hint) {
        g_autofree char *style = g_strconcat("hint", hint, NULL);
        g_object_set(gtk, "gtk-xft-hinting", !g_str_equal(hint, "none"), "gtk-xft-hintstyle", style, NULL);
    }
    fg_xsettings_set_font(font, smoothing, hint, order);
    publish_toolkit_settings();
}

static void fade_background(Output *out);

/* The color theme from Settings; org.stillo.desktop may come from an older release without the key. */
static GSettings *color_settings(void) {
    static GSettings *settings;
    static gboolean looked;
    if (!looked) {
        looked = TRUE;
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema =
            source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "color-theme")) settings = g_settings_new("org.stillo.desktop");
    }
    return settings;
}

static const FgPalette *chosen_palette(void) {
    GSettings *settings = color_settings();
    g_autofree char *id = settings ? g_settings_get_string(settings, "color-theme") : NULL;
    return fg_palette_find(id);
}

static void apply_appearance(void) {
    if (appearance_settings) {
        char *choice = g_settings_get_string(appearance_settings, "color-scheme");
        light = g_str_equal(choice, "prefer-light");
        g_free(choice);
    }
    const char *icons = fg_icon_theme(light);
    const FgPalette *palette = chosen_palette();
    g_autofree char *chosen = fg_palette_theme(palette, light);
    const char *theme = chosen;
    if (!has_data("icons", icons, "index.theme")) icons = "Adwaita";
    if (!has_data("themes", theme, "gtk-3.0/gtk.css")) theme = light ? "Adwaita" : "Adwaita-dark";
    if (fg_access_high_contrast()) theme = "HighContrast"; // the toolkit ships no inverse variant
    if (appearance_settings) {
        publish_preference("gtk-theme", theme);
        publish_preference("icon-theme", icons);
    }
    fg_banners_set_look(light, palette);
    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", !light,
                 "gtk-icon-theme-name", icons, "gtk-theme-name", theme, NULL);
    publish_toolkit_settings();
    for (guint i = 0; i < outputs->len; i++) {
        Output *out = g_ptr_array_index(outputs, i);
        fade_background(out);
        fg_dock_set_light(out->dock, light);
        GtkWidget *surfaces[] = {out->background, out->bar};
        for (size_t j = 0; j < G_N_ELEMENTS(surfaces); j++) {
            GtkStyleContext *context = gtk_widget_get_style_context(surfaces[j]);
            if (light) gtk_style_context_add_class(context, "fg-light");
            else gtk_style_context_remove_class(context, "fg-light");
        }
    }
    fg_desktop_widgets_restyle();
}

static void color_theme_changed(GSettings *settings, const char *key, gpointer unused) {
    (void)settings;
    (void)key;
    (void)unused;
    apply_appearance();
    /* GTK 4 apps take their accent from GNOME's fixed list. It is set on a change only, so that a color
     * someone picked for them by hand stays until they choose another theme here. */
    g_autoptr(GSettingsSchema) schema = NULL;
    if (appearance_settings) g_object_get(appearance_settings, "settings-schema", &schema, NULL);
    if (schema && g_settings_schema_has_key(schema, "accent-color"))
        publish_preference("accent-color", chosen_palette()->accent);
}

static void xwayland_started(GDBusConnection *bus, const char *name, const char *owner, gpointer data) {
    (void)bus; (void)name; (void)owner; (void)data;
    xwayland_ready = TRUE;
    publish_toolkit_settings();
}

static void xwayland_stopped(GDBusConnection *bus, const char *name, gpointer data) {
    (void)bus; (void)name; (void)data;
    xwayland_ready = FALSE;
}

static void scheme_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    apply_appearance();
}

static gboolean update_clock(gpointer data) {
    (void)data;
    GDateTime *now = g_date_time_new_now_local();
    char *text = g_date_time_format(now, "%a %d %b   %H:%M");
    for (guint i = 0; i < outputs->len; i++)
        gtk_label_set_text(GTK_LABEL(((Output *)g_ptr_array_index(outputs, i))->clock), text);
    g_free(text);
    g_date_time_unref(now);
    return G_SOURCE_CONTINUE;
}

/* ---- The wallpaper: each display's picture is painted once at its size, then copied on every redraw. ---- */
static GHashTable *pictures; /* file -> GdkPixbuf, kept while one change repaints every display */
static guint pictures_drop;

static gboolean drop_pictures(gpointer data) {
    (void)data;
    pictures_drop = 0;
    g_hash_table_remove_all(pictures);
    return G_SOURCE_REMOVE;
}

static GdkPixbuf *picture_at(const char *file) {
    if (!pictures) pictures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    GdkPixbuf *picture = g_hash_table_lookup(pictures, file);
    if (!picture) {
        g_autoptr(GError) error = NULL;
        GdkPixbuf *loaded = gdk_pixbuf_new_from_file(file, &error);
        if (loaded) picture = gdk_pixbuf_apply_embedded_orientation(loaded);
        g_clear_object(&loaded);
        if (!picture) {
            g_warning("Stillo wallpaper: %s", error ? error->message : file);
            return NULL;
        }
        g_hash_table_insert(pictures, g_strdup(file), picture);
    }
    if (!pictures_drop) pictures_drop = g_idle_add_full(G_PRIORITY_LOW, drop_pictures, NULL, NULL);
    return picture;
}

static Output *output_of(GdkMonitor *monitor) {
    for (guint i = 0; outputs && i < outputs->len; i++) {
        Output *out = g_ptr_array_index(outputs, i);
        if (out->monitor == monitor) return out;
    }
    return NULL;
}

/* ---- Dynamic wallpapers: sets of pictures that follow the time of day or the light and dark appearance ---- */
static GHashTable *decoding; /* .heic files whose pictures are being decoded */
static guint dynamic_timer;

static void background_changed(GSettings *settings, const char *key, gpointer data);

static void dynamic_decoded(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    g_autoptr(GError) error = NULL;
    g_autoptr(FgDynamic) d = fg_dynamic_load_finish(result, &error);
    if (!d) g_warning("Stillo dynamic wallpaper %s: %s", (char *)data, error->message);
    g_hash_table_remove(decoding, data);
    background_changed(NULL, NULL, NULL);
}

/* The set a file holds, or NULL for a still picture (and for a set still being decoded, with *pending). */
static FgDynamic *dynamic_set(const char *file, gboolean *pending) {
    *pending = FALSE;
    if (!fg_dynamic_candidate(file)) return NULL;
    g_autoptr(GError) error = NULL;
    FgDynamic *d = fg_dynamic_load(file, FALSE, &error);
    if (d) return d;
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PENDING)) {
        *pending = TRUE;
        if (!decoding) decoding = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        if (!g_hash_table_contains(decoding, file)) {
            char *key = g_strdup(file);
            g_hash_table_add(decoding, key);
            fg_dynamic_load_async(key, NULL, dynamic_decoded, key);
        }
    }
    return NULL;
}

/* What a display shows now: one picture, or two with how far the second is blended in. The blend is rounded
 * to 1/32, so that a slow transition repaints a few dozen times rather than every minute. */
typedef struct {
    char *from, *to;
    double blend;
    gboolean pending;
} Shown;

static void shown_clear(Shown *shown) {
    g_clear_pointer(&shown->from, g_free);
    g_clear_pointer(&shown->to, g_free);
}

static char *shown_for(Output *out, Shown *shown) {
    memset(shown, 0, sizeof *shown);
    g_autofree char *choice = fg_background_choice(background_settings, fg_monitor_connector(out->monitor), !light);
    g_autofree char *file = fg_background_file(choice, !light);
    g_autoptr(FgDynamic) d = file ? dynamic_set(file, &shown->pending) : NULL;
    if (d) {
        FgDynamicPrefs prefs;
        fg_dynamic_prefs_read(background_settings, &prefs);
        FgDynamicFrame frame;
        fg_dynamic_frame_now(d, &prefs, !light, -1, &frame);
        fg_dynamic_prefs_clear(&prefs);
        shown->from = g_strdup(frame.from);
        double blend = round(frame.blend * 32) / 32;
        if (frame.to && blend >= 1) {
            g_free(shown->from);
            shown->from = g_strdup(frame.to);
        } else if (frame.to && blend > 0) {
            shown->to = g_strdup(frame.to);
            shown->blend = blend;
        }
    } else if (!shown->pending) {
        shown->from = g_steal_pointer(&file);
    }
    GdkRGBA color;
    fg_background_color(background_settings, &color);
    return g_strdup_printf("%s|%s|%.4f|%d|%.3f,%.3f,%.3f", shown->from ? shown->from : "", shown->to ? shown->to : "",
                           shown->blend, fg_background_fit(background_settings), color.red, color.green, color.blue);
}

/* The display's background at width x height logical pixels and the given scale, painted when missing. */
static cairo_surface_t *painted_background(Output *out, int width, int height, int scale) {
    if (out->painted && cairo_image_surface_get_width(out->painted) == width * scale &&
        cairo_image_surface_get_height(out->painted) == height * scale)
        return out->painted;
    g_clear_pointer(&out->painted, cairo_surface_destroy);
    out->painted = cairo_image_surface_create(CAIRO_FORMAT_RGB24, MAX(1, width * scale), MAX(1, height * scale));
    cairo_surface_set_device_scale(out->painted, scale, scale);
    Shown shown;
    g_free(out->state);
    out->state = shown_for(out, &shown);
    GdkPixbuf *picture = shown.from ? picture_at(shown.from) : NULL;
    if (!picture && !shown.pending && shown.from && g_strcmp0(shown.from, fg_background_builtin(!light)) != 0)
        picture = picture_at(fg_background_builtin(!light));
    GdkRGBA color;
    fg_background_color(background_settings, &color);
    FgFit fit = fg_background_fit(background_settings);
    cairo_t *cr = cairo_create(out->painted);
    fg_background_paint(cr, picture, picture ? gdk_pixbuf_get_width(picture) : 0,
                        picture ? gdk_pixbuf_get_height(picture) : 0, fit, &color, width, height, scale);
    GdkPixbuf *next = shown.to ? picture_at(shown.to) : NULL;
    if (next) {
        cairo_push_group(cr);
        fg_background_paint(cr, next, gdk_pixbuf_get_width(next), gdk_pixbuf_get_height(next), fit, &color,
                            width, height, scale);
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, shown.blend);
    }
    cairo_destroy(cr);
    shown_clear(&shown);
    return out->painted;
}

/* ---- Crossfades: a new background fades in over the old one, unless motion is reduced ---- */
enum { FADE_MS = 1400 };

static gboolean fade_step(GtkWidget *widget, double t, gpointer data) {
    Output *out = data;
    out->fade_progress = t;
    gtk_widget_queue_draw(widget);
    if (t < 1) return G_SOURCE_CONTINUE;
    g_clear_pointer(&out->fading, cairo_surface_destroy);
    out->fade_tick = 0;
    return G_SOURCE_REMOVE;
}

static void fade_background(Output *out) {
    if (out->painted && gtk_widget_get_mapped(out->background)) {
        /* A fade interrupted by another change keeps the older picture. */
        if (!out->fading) out->fading = g_steal_pointer(&out->painted);
        else g_clear_pointer(&out->painted, cairo_surface_destroy);
        out->fade_progress = 0;
        fg_animate(out->background, &out->fade_tick, FADE_MS, FG_SMOOTHSTEP, FALSE, fade_step, out);
    } else {
        g_clear_pointer(&out->painted, cairo_surface_destroy);
        if (out->fade_tick) gtk_widget_remove_tick_callback(out->background, out->fade_tick);
        out->fade_tick = 0;
        g_clear_pointer(&out->fading, cairo_surface_destroy);
    }
    g_clear_pointer(&out->state, g_free);
    gtk_widget_queue_draw(out->background);
}

static void background_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    for (guint i = 0; outputs && i < outputs->len; i++) fade_background(g_ptr_array_index(outputs, i));
}

/* Once a minute: a display whose dynamic wallpaper has moved on fades to its new picture. */
static gboolean dynamic_check(gpointer data) {
    (void)data;
    for (guint i = 0; outputs && i < outputs->len; i++) {
        Output *out = g_ptr_array_index(outputs, i);
        if (!out->state) continue;
        Shown shown;
        g_autofree char *state = shown_for(out, &shown);
        shown_clear(&shown);
        if (!g_str_equal(state, out->state)) fade_background(out);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean draw_wallpaper(GtkWidget *widget, cairo_t *cr, gpointer data) {
    /* FALSE: the window then draws its children, the desktop widgets, above the picture. */
    Output *out = data;
    int width = gtk_widget_get_allocated_width(widget);
    int height = gtk_widget_get_allocated_height(widget);
    cairo_set_source_surface(cr, painted_background(out, width, height, gtk_widget_get_scale_factor(widget)), 0, 0);
    cairo_paint(cr);
    if (out->fading) {
        cairo_set_source_surface(cr, out->fading, 0, 0);
        cairo_paint_with_alpha(cr, 1 - out->fade_progress);
    }
    return FALSE;
}

/* Three box-blur passes over a small premultiplied image approach a Gaussian; edges repeat. */
static void soften(cairo_surface_t *surface, int radius) {
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface) / 4;
    guint32 *px = (guint32 *)cairo_image_surface_get_data(surface);
    guint32 *line = g_new(guint32, MAX(w, h));
    int span = 2 * radius + 1;
    for (int pass = 0; pass < 3; pass++)
        for (int dir = 0; dir < 2; dir++) {
            int lines = dir ? w : h, len = dir ? h : w, step = dir ? stride : 1;
            for (int l = 0; l < lines; l++) {
                guint32 *base = dir ? px + l : px + (gsize)l * stride;
                for (int i = 0; i < len; i++) line[i] = base[(gsize)i * step];
                guint32 sum[4] = {0};
                for (int i = -radius; i <= radius; i++)
                    for (int c = 0; c < 4; c++) sum[c] += (line[CLAMP(i, 0, len - 1)] >> (8 * c)) & 0xff;
                for (int i = 0; i < len; i++) {
                    guint32 v = 0;
                    for (int c = 0; c < 4; c++) v |= ((sum[c] + span / 2) / span) << (8 * c);
                    base[(gsize)i * step] = v;
                    guint32 out = line[CLAMP(i - radius, 0, len - 1)], in = line[CLAMP(i + radius + 1, 0, len - 1)];
                    for (int c = 0; c < 4; c++) sum[c] += ((in >> (8 * c)) & 0xff) - ((out >> (8 * c)) & 0xff);
                }
            }
        }
    g_free(line);
    cairo_surface_mark_dirty(surface);
}

/* The overview backdrop on Xorg: the wallpaper made small and blurred; painting it large softens it more. */
static cairo_surface_t *blurred_background(Output *out, int width, int height, int scale) {
    cairo_surface_t *painted = painted_background(out, width, height, scale);
    if (out->blurred && cairo_surface_get_user_data(out->blurred, (const cairo_user_data_key_t *)&out->blurred) == painted)
        return out->blurred;
    g_clear_pointer(&out->blurred, cairo_surface_destroy);
    int w = MAX(8, width / 16), h = MAX(6, height / 16);
    out->blurred = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(out->blurred);
    cairo_scale(cr, (double)w / width, (double)h / height);
    cairo_set_source_surface(cr, painted, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);
    soften(out->blurred, MAX(2, w / 40));
    cairo_surface_set_user_data(out->blurred, (const cairo_user_data_key_t *)&out->blurred, painted, NULL);
    return out->blurred;
}

/* The desktop widgets' frosted glass: the wallpaper under a widget, softened. A quarter-size copy is blurred
 * once per picture and display, then scaled up, which softens it further. */
static cairo_surface_t *frosted_background(Output *out, int width, int height, int scale) {
    cairo_surface_t *painted = painted_background(out, width, height, scale);
    if (out->frosted && cairo_surface_get_user_data(out->frosted, (const cairo_user_data_key_t *)&out->frosted) == painted)
        return out->frosted;
    g_clear_pointer(&out->frosted, cairo_surface_destroy);
    int w = MAX(8, width / 4), h = MAX(6, height / 4);
    out->frosted = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(out->frosted);
    cairo_scale(cr, (double)w / width, (double)h / height);
    cairo_set_source_surface(cr, painted, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);
    soften(out->frosted, 6);
    cairo_surface_set_user_data(out->frosted, (const cairo_user_data_key_t *)&out->frosted, painted, NULL);
    return out->frosted;
}

gboolean fg_paint_desktop_glass(GtkWidget *widget, cairo_t *cr) {
    GtkWidget *top = gtk_widget_get_toplevel(widget);
    GdkWindow *window = gtk_widget_get_window(top);
    GdkMonitor *monitor = window ? gdk_display_get_monitor_at_window(gtk_widget_get_display(widget), window) : NULL;
    Output *out = monitor ? output_of(monitor) : NULL;
    for (guint i = 0; !out && outputs && i < outputs->len; i++) {
        Output *o = g_ptr_array_index(outputs, i);
        if (o->background == top) out = o;
    }
    if (!out) return FALSE;
    int width = gtk_widget_get_allocated_width(top), height = gtk_widget_get_allocated_height(top), dx = 0, dy = 0;
    gtk_widget_translate_coordinates(widget, top, 0, 0, &dx, &dy);
    cairo_surface_t *soft = frosted_background(out, width, height, gtk_widget_get_scale_factor(widget));
    cairo_save(cr);
    cairo_translate(cr, -dx, -dy);
    cairo_scale(cr, (double)width / cairo_image_surface_get_width(soft), (double)height / cairo_image_surface_get_height(soft));
    cairo_set_source_surface(cr, soft, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    cairo_restore(cr);
    return TRUE;
}

gboolean fg_shell_light(void) {
    return light;
}

/* The display's wallpaper scaled into a w x h box, for workspace thumbnails. */
void fg_paint_wallpaper_thumb(GtkWidget *widget, cairo_t *cr, double w, double h) {
    GdkWindow *window = gtk_widget_get_window(gtk_widget_get_toplevel(widget));
    GdkMonitor *monitor = window ? gdk_display_get_monitor_at_window(gtk_widget_get_display(widget), window) : NULL;
    Output *out = monitor ? output_of(monitor) : NULL;
    if (!out) {
        cairo_set_source_rgb(cr, 0.17, 0.17, 0.18);
        cairo_paint(cr);
        return;
    }
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    cairo_save(cr);
    cairo_scale(cr, w / MAX(1, area.width), h / MAX(1, area.height));
    cairo_set_source_surface(cr, painted_background(out, area.width, area.height, gtk_widget_get_scale_factor(widget)), 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
}

gboolean fg_draw_overview_wallpaper(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    GtkWidget *top = gtk_widget_get_toplevel(widget);
    GdkWindow *window = gtk_widget_get_window(top);
    GdkMonitor *monitor = window ? gdk_display_get_monitor_at_window(gtk_widget_get_display(widget), window) : NULL;
    Output *out = monitor ? output_of(monitor) : NULL;
    if (!out) {
        cairo_set_source_rgb(cr, 0.12, 0.16, 0.22);
        cairo_paint(cr);
        return TRUE;
    }
    GdkRectangle area;
    int x = 0, y = 0, dx = 0, dy = 0;
    gdk_monitor_get_geometry(monitor, &area);
    gdk_window_get_origin(window, &x, &y);
    gtk_widget_translate_coordinates(widget, top, 0, 0, &dx, &dy);
    cairo_surface_t *soft = blurred_background(out, area.width, area.height, gtk_widget_get_scale_factor(widget));
    cairo_save(cr);
    cairo_translate(cr, area.x - x - dx, area.y - y - dy);
    cairo_scale(cr, (double)area.width / cairo_image_surface_get_width(soft),
                (double)area.height / cairo_image_surface_get_height(soft));
    cairo_set_source_surface(cr, soft, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    cairo_restore(cr);
    /* A neutral veil, as on Wayland: the previews and the library read clearly over any picture. */
    cairo_set_source_rgba(cr, 0.07, 0.07, 0.08, light ? 0.16 : 0.30);
    cairo_paint(cr);
    return TRUE;
}

/* ---- The desktop menu: a right click on the empty wallpaper, as in GNOME. ---- */
static void desktop_run(GtkMenuItem *entry, gpointer command) {
    GtkWidget *from = gtk_menu_get_attach_widget(GTK_MENU(gtk_widget_get_parent(GTK_WIDGET(entry))));
    GError *error = NULL;
    GAppInfo *app = g_app_info_create_from_commandline(command, NULL, G_APP_INFO_CREATE_SUPPORTS_STARTUP_NOTIFICATION,
                                                       &error);
    if (!app) {
        g_warning("Stillo desktop menu: %s", error->message);
        g_clear_error(&error);
        return;
    }
    fg_shell_launch(app, from ? from : GTK_WIDGET(entry));
    g_object_unref(app);
}

static void desktop_entry(GtkWidget *menu, const char *label, const char *icon, const char *command) {
    GtkWidget *entry = fg_dock_menu_row(menu, label, icon);
    g_signal_connect(entry, "activate", G_CALLBACK(desktop_run), (gpointer)command);
}

static void desktop_lock_widgets(GtkMenuItem *entry, gpointer data) {
    (void)entry; (void)data;
    fg_desktop_widgets_set_locked(!fg_desktop_widgets_locked());
}

static gboolean desktop_press(GtkWidget *background, GdkEventButton *event, gpointer data) {
    (void)data;
    if (event->type != GDK_BUTTON_PRESS || event->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkWidget *menu = fg_dock_menu_new();
    desktop_entry(menu, "Change Background\u2026", "preferences-desktop-wallpaper-symbolic",
                  "stillo-settings --page background");
    desktop_entry(menu, "Edit Widgets\u2026", "view-grid-symbolic", "stillo-settings --page widgets");
    GtkWidget *lock = fg_dock_menu_row(menu, fg_desktop_widgets_locked() ? "Unlock Widgets" : "Lock Widgets",
                                       fg_desktop_widgets_locked() ? "changes-allow-symbolic" : "changes-prevent-symbolic");
    g_signal_connect(lock, "activate", G_CALLBACK(desktop_lock_widgets), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    desktop_entry(menu, "Display Settings", "video-display-symbolic", "stillo-displays");
    desktop_entry(menu, "Settings", "emblem-system-symbolic", "stillo-settings");
    gtk_menu_attach_to_widget(GTK_MENU(menu), background, NULL);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
    return TRUE;
}

/* Xorg: a press on the bar's empty space that is dragged down below the bar hands the pointer to the window
 * manager, which moves the maximized or full-height snapped window under it (_STILLO_BAR_DRAG). On Wayland the
 * compositor sees the drag leave the bar itself. */
static struct { GtkWidget *bar; double x, y; } bar_drag;

static gboolean bar_press(GtkWidget *bar, GdkEventButton *event, gpointer data) {
    (void)data;
    if (event->type == GDK_BUTTON_PRESS && event->button == GDK_BUTTON_PRIMARY) {
        bar_drag.bar = bar;
        bar_drag.x = event->x_root;
        bar_drag.y = event->y_root;
    }
    return FALSE;
}

static gboolean bar_release(GtkWidget *bar, GdkEventButton *event, gpointer data) {
    (void)bar; (void)event; (void)data;
    bar_drag.bar = NULL;
    return FALSE;
}

static gboolean bar_motion(GtkWidget *bar, GdkEventMotion *event, gpointer data) {
    (void)data;
    if (bar_drag.bar != bar || !(event->state & GDK_BUTTON1_MASK)) return FALSE;
    int top, height = gtk_widget_get_allocated_height(bar);
    gdk_window_get_origin(gtk_widget_get_window(bar), NULL, &top);
    if (event->y_root < top + height + 2 && event->y_root - bar_drag.y < 12) return FALSE;
    bar_drag.bar = NULL;
    GdkDisplay *display = gtk_widget_get_display(bar);
    gdk_seat_ungrab(gdk_display_get_default_seat(display));
    int scale = gdk_window_get_scale_factor(gtk_widget_get_window(bar));
    Display *xdisplay = GDK_DISPLAY_XDISPLAY(display);
    Window root = DefaultRootWindow(xdisplay);
    XUngrabPointer(xdisplay, event->time); /* the implicit grab of the press */
    XEvent e = {0};
    e.xclient.type = ClientMessage;
    e.xclient.window = root;
    e.xclient.message_type = XInternAtom(xdisplay, "_STILLO_BAR_DRAG", False);
    e.xclient.format = 32;
    e.xclient.data.l[0] = (long)(event->x_root * scale);
    e.xclient.data.l[1] = (long)(event->y_root * scale);
    e.xclient.data.l[2] = (long)event->time;
    XSendEvent(xdisplay, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(xdisplay);
    return TRUE;
}

/* Like the macOS menu bar, the top left names the app in front: its icon and name, or Stillo's own mark when no
 * window has focus. The button still opens the app library. */
static void show_brand(Output *out, GIcon *icon, const char *name) {
    if (icon) {
        gtk_image_set_from_gicon(GTK_IMAGE(out->brand_icon), icon, GTK_ICON_SIZE_MENU);
        gtk_image_set_pixel_size(GTK_IMAGE(out->brand_icon), 20);
    } else {
        GdkPixbuf *mark = gdk_pixbuf_new_from_file_at_scale(STILLO_MARK, 22, 22, TRUE, NULL);
        if (mark) gtk_image_set_from_pixbuf(GTK_IMAGE(out->brand_icon), mark);
        else gtk_image_set_from_icon_name(GTK_IMAGE(out->brand_icon), "view-grid-symbolic", GTK_ICON_SIZE_MENU);
        g_clear_object(&mark);
    }
    gtk_label_set_text(GTK_LABEL(out->brand_name), name);
}

static void focused_app_changed(gpointer data) {
    (void)data;
    FgTask *front = NULL;
    GPtrArray *tasks = fg_tasks_list();
    for (guint i = 0; i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        gboolean own = task->app_id && (g_str_equal(task->app_id, "stillo-shell") ||
                                        g_str_equal(task->app_id, g_get_prgname() ? g_get_prgname() : ""));
        if (task->active && !task->minimized && !own && (!front || task->focus_order > front->focus_order)) front = task;
    }
    GDesktopAppInfo *app = front ? fg_task_app(front) : NULL;
    g_autofree char *fallback = front && !app && front->app_id ? g_strdup(front->app_id) : NULL;
    g_ptr_array_unref(tasks);
    const char *name = app ? g_app_info_get_name(G_APP_INFO(app)) : fallback && *fallback ? fallback : "Stillo";
    GIcon *icon = app ? g_app_info_get_icon(G_APP_INFO(app)) : NULL;
    if (!app && fallback && *fallback) icon = g_themed_icon_new("application-x-executable");
    else if (icon) g_object_ref(icon);
    for (guint i = 0; outputs && i < outputs->len; i++) show_brand(g_ptr_array_index(outputs, i), icon, name);
    g_clear_object(&icon);
}

typedef enum { BACKGROUND, BAR } Surface;
static GtkWidget *surface_new(GdkMonitor *monitor, Surface kind) {
    GtkWindow *window = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
    gtk_window_set_title(window, kind == BACKGROUND ? "Stillo Wallpaper" : "Stillo Panel");
    gtk_window_set_decorated(window, FALSE);
    gtk_window_set_accept_focus(window, FALSE);
    gtk_window_set_focus_on_map(window, FALSE);
    gtk_window_set_skip_taskbar_hint(window, TRUE);
    gtk_window_set_skip_pager_hint(window, TRUE);
    GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(GTK_WIDGET(window)));
    if (visual) gtk_widget_set_visual(GTK_WIDGET(window), visual);
    style(GTK_WIDGET(window), "fg-surface");
    if (light) style(GTK_WIDGET(window), "fg-light");
    if (x11) {
        gtk_window_set_type_hint(window, kind == BACKGROUND ? GDK_WINDOW_TYPE_HINT_DESKTOP : GDK_WINDOW_TYPE_HINT_DOCK);
        if (kind == BACKGROUND) gtk_window_set_keep_below(window, TRUE);
        else gtk_window_set_keep_above(window, TRUE);
        gtk_window_stick(window);
    } else {
        gtk_layer_init_for_window(window);
        gtk_layer_set_namespace(window, kind == BACKGROUND ? "stillo-wallpaper" : "stillo-bar");
        gtk_layer_set_monitor(window, monitor);
        gtk_layer_set_layer(window, kind == BACKGROUND ? GTK_LAYER_SHELL_LAYER_BACKGROUND : GTK_LAYER_SHELL_LAYER_TOP);
        gtk_layer_set_keyboard_mode(window, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_layer_set_anchor(window, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(window, GTK_LAYER_SHELL_EDGE_BOTTOM, kind != BAR);
        gtk_layer_set_anchor(window, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
        gtk_layer_set_anchor(window, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_exclusive_zone(window, kind == BACKGROUND ? -1 : bar_height);
    }
    return GTK_WIDGET(window);
}

static void position_output(Output *out) {
    if (!x11) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(out->monitor, &area);
    gtk_window_move(GTK_WINDOW(out->background), area.x, area.y);
    gtk_window_resize(GTK_WINDOW(out->background), area.width, area.height);
    gtk_window_move(GTK_WINDOW(out->bar), area.x, area.y);
    gtk_window_resize(GTK_WINDOW(out->bar), area.width, bar_height);
    GdkWindow *bar = gtk_widget_get_window(out->bar);
    if (bar) {
        /* Reserve the bar's height on this monitor only. */
        int scale = gdk_window_get_scale_factor(bar);
        long strut[12] = {0};
        strut[2] = (area.y + bar_height) * scale;
        strut[8] = area.x * scale;
        strut[9] = (area.x + area.width) * scale - 1;
        gdk_property_change(bar, gdk_atom_intern_static_string("_NET_WM_STRUT_PARTIAL"),
                            gdk_atom_intern_static_string("CARDINAL"), 32, GDK_PROP_MODE_REPLACE, (guchar *)strut, 12);
    }
}

static void monitor_geometry(GdkMonitor *monitor, GParamSpec *property, gpointer data) {
    (void)monitor; (void)property;
    position_output(data);
}

static void add_output(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display; (void)data;
    Output *out = g_new0(Output, 1);
    out->monitor = g_object_ref(monitor);
    out->background = surface_new(monitor, BACKGROUND);
    g_signal_connect(out->background, "draw", G_CALLBACK(draw_wallpaper), out);
    gtk_widget_add_events(out->background, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(out->background, "button-press-event", G_CALLBACK(desktop_press), NULL);
    fg_desktop_widgets_attach(monitor, out->background);
    out->bar = surface_new(monitor, BAR);
    g_object_set_data(G_OBJECT(out->bar), "fg-panel-monitor", monitor);
    if (x11) {
        gtk_widget_add_events(out->bar, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_BUTTON1_MOTION_MASK);
        g_signal_connect(out->bar, "button-press-event", G_CALLBACK(bar_press), NULL);
        g_signal_connect(out->bar, "button-release-event", G_CALLBACK(bar_release), NULL);
        g_signal_connect(out->bar, "motion-notify-event", G_CALLBACK(bar_motion), NULL);
    }
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    style(bar, "fg-bar");
    gtk_widget_set_size_request(bar, -1, bar_height);
    gtk_container_add(GTK_CONTAINER(out->bar), bar);

    GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    GdkPixbuf *mark = gdk_pixbuf_new_from_file_at_scale(STILLO_MARK, 22, 22, TRUE, NULL);
    GtkWidget *icon = mark ? gtk_image_new_from_pixbuf(mark) : icon_by_name("view-grid-symbolic", 18);
    g_clear_object(&mark);
    out->brand_icon = icon;
    gtk_box_pack_start(GTK_BOX(brand), icon, FALSE, FALSE, 0);
    GtkWidget *wordmark = gtk_label_new("Stillo");
    style(wordmark, "fg-brand");
    gtk_label_set_ellipsize(GTK_LABEL(wordmark), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(wordmark), 32);
    out->brand_name = wordmark;
    gtk_box_pack_start(GTK_BOX(brand), wordmark, FALSE, FALSE, 0);
    GtkWidget *launcher = icon_button("Show applications", brand);
    g_signal_connect(launcher, "clicked", G_CALLBACK(toggle_launcher), monitor);
    gtk_box_pack_start(GTK_BOX(bar), launcher, FALSE, FALSE, 0);
    out->clock = gtk_label_new(NULL);
    style(out->clock, "fg-clock");
    gtk_box_set_center_widget(GTK_BOX(bar), fg_notification_center_button(monitor, out->clock));
    /* Network, sound, battery, Dark Style, plugin toggles and the session actions all live in one status pill. */
    gtk_box_pack_end(GTK_BOX(bar), fg_status_button_new(monitor), FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), fg_tray_view_new(), FALSE, FALSE, 0);

    out->dock = fg_dock_new(monitor);
    g_ptr_array_add(outputs, out);
    update_clock(NULL);
    gtk_widget_show_all(out->background);
    gtk_widget_show_all(out->bar);
    fg_hover_probe_install(out->bar, launcher, monitor);
    position_output(out);
    out->geometry_signal = g_signal_connect(monitor, "notify::geometry", G_CALLBACK(monitor_geometry), out);
    focused_app_changed(NULL); /* a display added later names the app in front too */
}

static void output_free(gpointer data) {
    Output *out = data;
    g_signal_handler_disconnect(out->monitor, out->geometry_signal);
    fg_desktop_widgets_detach(out->monitor);
    fg_dock_free(out->dock);
    gtk_widget_destroy(out->bar);
    gtk_widget_destroy(out->background);
    g_clear_pointer(&out->painted, cairo_surface_destroy);
    g_clear_pointer(&out->fading, cairo_surface_destroy);
    g_clear_pointer(&out->blurred, cairo_surface_destroy);
    g_clear_pointer(&out->frosted, cairo_surface_destroy);
    g_free(out->state);
    g_object_unref(out->monitor);
    g_free(out);
}

static void remove_output(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display; (void)data;
    fg_launcher_close();
    fg_notification_center_close();
    fg_status_panel_close();
    for (guint i = 0; i < outputs->len; i++) {
        Output *out = g_ptr_array_index(outputs, i);
        if (out->monitor == monitor) {
            g_ptr_array_remove_index(outputs, i);
            break;
        }
    }
}

static void install_styles(const char *name, guint priority, const char *const *sheets) {
    g_autoptr(GString) text = g_string_new(NULL);
    for (; *sheets; ++sheets) {
        g_string_append(text, *sheets);
        g_string_append_c(text, '\n');
    }
    g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
    g_autoptr(GError) error = NULL;
    if (!gtk_css_provider_load_from_data(css, text->str, text->len, &error))
        g_printerr("Stillo %s style: %s\n", name, error->message);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css), priority);
}

int main(int argc, char **argv) {
    if (argc >= 2 && g_str_equal(argv[1], "--open-profile")) {
        /* A short-lived launcher for session restore: it needs no running shell, and works without a display. */
        gtk_init_check(&argc, &argv);
        return fg_profiles_open_command(argc == 4 ? argv[2] : NULL, argc == 4 ? argv[3] : NULL);
    }
    if (argc >= 2 && g_str_equal(argv[1], "--open-uri")) {
        /* The handler of a profiled app's URL scheme: hands the link to the profile that asked for it. */
        gtk_init_check(&argc, &argv);
        return fg_profile_links_open_command(argc == 4 ? argv[2] : NULL, argc == 4 ? argv[3] : NULL);
    }
    gtk_init(&argc, &argv);
    g_set_application_name("Stillo Shell");
    GdkDisplay *display = gdk_display_get_default();
    x11 = GDK_IS_X11_DISPLAY(display);
    if (!x11 && !gtk_layer_is_supported()) {
        g_printerr("Stillo Shell requires wlr-layer-shell on Wayland.\n");
        return 1;
    }
    gboolean clipboard_guard = fg_stillo_session() && fg_clipboard_guard_supported();
    const char *base[] = {stylesheet, clipboard_guard ? fg_clipboard_notice_css : "", fg_dock_css, NULL};
    install_styles("shell", GTK_STYLE_PROVIDER_PRIORITY_APPLICATION, base);
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.gnome.desktop.interface", TRUE) : NULL;
    if (schema) {
        if (g_strcmp0(g_getenv("DCONF_PROFILE"), STILLO_DATA_DIR "/dconf-profile") == 0 &&
            g_settings_schema_has_key(schema, "color-scheme"))
            appearance_settings = g_settings_new_full(schema, NULL, NULL);
        g_settings_schema_unref(schema);
    }
    outputs = g_ptr_array_new_with_free_func(output_free);
    background_settings = fg_background_settings();
    if (background_settings) g_signal_connect(background_settings, "changed", G_CALLBACK(background_changed), NULL);
    /* Accessibility reloads its own provider on settings changes. Panel rules keep the
     * same priority and are added after it, so they still win regardless of specificity. */
    fg_access_init(apply_appearance);
    const char *panels[] = {fg_notification_css, fg_status_css, NULL};
    install_styles("panels", GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1, panels);
    fg_session_init();
    apply_appearance();
    if (color_settings())
        g_signal_connect(color_settings(), "changed::color-theme", G_CALLBACK(color_theme_changed), NULL);
    fg_banners_init(light, chosen_palette());
    g_autoptr(GSettings) window_settings = NULL;
    if (appearance_settings) {
        window_settings = g_settings_new("org.gnome.desktop.wm.preferences");
        g_signal_connect(window_settings, "changed::button-layout", G_CALLBACK(buttons_changed), NULL);
        buttons_changed(window_settings, "button-layout", NULL);
        g_signal_connect(appearance_settings, "changed::color-scheme", G_CALLBACK(scheme_changed), NULL);
        g_signal_connect(appearance_settings, "changed::enable-animations", G_CALLBACK(motion_changed), NULL);
        motion_changed(appearance_settings, "enable-animations", NULL);
        const char *font_keys[] = {"font-name", "font-antialiasing", "font-hinting", "font-rgba-order"};
        for (size_t i = 0; i < G_N_ELEMENTS(font_keys); i++) {
            g_autofree char *signal = g_strconcat("changed::", font_keys[i], NULL);
            g_signal_connect(appearance_settings, signal, G_CALLBACK(font_changed), NULL);
        }
        font_changed(appearance_settings, "font-name", NULL);
    }
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus) {
        g_printerr("Session bus unavailable: %s\n", error->message);
        g_clear_error(&error);
    }
    fg_tray_init(bus);
    guint xwayland_watch = 0;
    if (bus && !x11 && fg_stillo_session()) {
        /* The bridge acquires this name after connecting to an already-running Xwayland. */
        xwayland_watch = g_bus_watch_name_on_connection(bus, "org.stillo.XwaylandTray", G_BUS_NAME_WATCHER_FLAGS_NONE,
            xwayland_started, xwayland_stopped, NULL, NULL);
    }
    if (fg_stillo_session()) {
        fg_plugins_init();
        fg_plugin_shortcuts_init();
    }
    if (clipboard_guard) fg_clipboard_guard_init();
    fg_desktop_widgets_init(bus);
    fg_launcher_init(bus);
    for (int i = 0; i < gdk_display_get_n_monitors(display); i++)
        add_output(display, gdk_display_get_monitor(display, i), NULL);
    fg_tasks_watch(focused_app_changed, NULL);
    focused_app_changed(NULL);
    fg_tasks_init();
    fg_profile_links_init();
    g_signal_connect(display, "monitor-added", G_CALLBACK(add_output), NULL);
    g_signal_connect(display, "monitor-removed", G_CALLBACK(remove_output), NULL);
    clock_timer = g_timeout_add_seconds(10, update_clock, NULL);
    dynamic_timer = g_timeout_add_seconds(60, dynamic_check, NULL);
    gtk_main();
    g_source_remove(clock_timer);
    g_source_remove(dynamic_timer);
    if (xwayland_watch) g_bus_unwatch_name(xwayland_watch);
    g_ptr_array_unref(outputs);
    g_clear_object(&appearance_settings);
    g_clear_object(&bus);
    g_clear_object(&background_settings);
    return 0;
}
