#include "background.h"

#ifndef STILLO_DATA_DIR
#define STILLO_DATA_DIR "/usr/share/stillo"
#endif

GSettings *fg_background_settings(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, FG_BACKGROUND_SCHEMA, TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

gboolean fg_background_dark(GSettings *interface) {
    if (!interface) return TRUE;
    g_autofree char *scheme = g_settings_get_string(interface, "color-scheme");
    return !g_str_equal(scheme, "prefer-light");
}

FgFit fg_background_fit(GSettings *settings) {
    return settings ? (FgFit)g_settings_get_enum(settings, "picture-options") : FG_FIT_FILL;
}

char *fg_background_choice(GSettings *settings, const char *connector, gboolean dark) {
    if (!settings) return g_strdup(FG_BACKGROUND_DEFAULT);
    if (connector && *connector) {
        /* Per-display entries: "Virtual-1" for light (and dark, unless "Virtual-1@dark" is there). */
        g_autoptr(GVariant) map = g_settings_get_value(settings, "monitor-pictures");
        g_autofree char *dark_key = g_strconcat(connector, "@dark", NULL);
        const char *found = NULL;
        if (dark) g_variant_lookup(map, dark_key, "&s", &found);
        if (!found) g_variant_lookup(map, connector, "&s", &found);
        if (found) return g_strdup(found);
    }
    return g_settings_get_string(settings, dark ? "picture-uri-dark" : "picture-uri");
}

const char *fg_background_builtin(gboolean dark) {
    return dark ? STILLO_DATA_DIR "/wallpaper-dark.jpg" : STILLO_DATA_DIR "/wallpaper-light.jpg";
}

char *fg_background_file(const char *choice, gboolean dark) {
    if (g_strcmp0(choice, FG_BACKGROUND_SOLID) == 0) return NULL;
    if (choice && *choice) {
        g_autofree char *path = g_str_has_prefix(choice, "/") ? g_strdup(choice) : g_filename_from_uri(choice, NULL, NULL);
        if (path && g_file_test(path, G_FILE_TEST_IS_REGULAR)) return g_steal_pointer(&path);
    }
    return g_strdup(fg_background_builtin(dark));
}

void fg_background_color(GSettings *settings, GdkRGBA *color) {
    g_autofree char *text = settings ? g_settings_get_string(settings, "primary-color") : NULL;
    if (!text || !gdk_rgba_parse(color, text)) gdk_rgba_parse(color, "#1f2a37");
    color->alpha = 1;
}

void fg_background_paint(cairo_t *cr, GdkPixbuf *picture, int real_w, int real_h, FgFit fit,
                         const GdkRGBA *color, double w, double h, double monitor_scale) {
    cairo_save(cr);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_clip(cr);
    gdk_cairo_set_source_rgba(cr, color);
    cairo_paint(cr);
    if (!picture || real_w <= 0 || real_h <= 0 || w <= 0 || h <= 0) {
        cairo_restore(cr);
        return;
    }
    if (monitor_scale <= 0) monitor_scale = 1;
    /* The picture's size on this display, in logical pixels. */
    double pw = real_w, ph = real_h;
    if (fit == FG_FIT_FILL || fit == FG_FIT_FIT) {
        double fill = fit == FG_FIT_FILL ? MAX(w / real_w, h / real_h) : MIN(w / real_w, h / real_h);
        pw = real_w * fill;
        ph = real_h * fill;
    } else {
        pw = real_w / monitor_scale;
        ph = real_h / monitor_scale;
    }
    double sx = pw / gdk_pixbuf_get_width(picture), sy = ph / gdk_pixbuf_get_height(picture);
    if (fit == FG_FIT_TILE) {
        cairo_scale(cr, sx, sy);
        gdk_cairo_set_source_pixbuf(cr, picture, 0, 0);
        cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_REPEAT);
        cairo_rectangle(cr, 0, 0, w / sx, h / sy);
        cairo_fill(cr);
    } else {
        cairo_translate(cr, (w - pw) / 2, (h - ph) / 2);
        cairo_scale(cr, sx, sy);
        gdk_cairo_set_source_pixbuf(cr, picture, 0, 0);
        /* Pad keeps a filled picture's scaled edge from blending with the color behind it. */
        if (fit == FG_FIT_FILL) cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_rectangle(cr, 0, 0, gdk_pixbuf_get_width(picture), gdk_pixbuf_get_height(picture));
        cairo_fill(cr);
    }
    cairo_restore(cr);
}
