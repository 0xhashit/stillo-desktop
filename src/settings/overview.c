#include "settings.h"

/* Settings > Multitasking > Overview: how large the window titles and app icons under the previews are. Both
 * sessions read the sizes each time the overview opens (src/wayland/overview.c, src/shell/x11-previews.c). The
 * sample on top shows a caption at its real size. */

enum { SAMPLE_HEIGHT = 230 };

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

/* One preview with its caption, centred on cx; both captions sit on the same line. */
static void draw_window(GtkWidget *widget, cairo_t *cr, double cx, double top, double w, double h, gboolean dark,
                        const char *icon, const char *title, int text, int size) {
    rounded(cr, cx - w / 2, top + 3, w, h, 10);
    cairo_set_source_rgba(cr, 0, 0, 0, .20);
    cairo_fill(cr);
    rounded(cr, cx - w / 2, top, w, h, 10);
    cairo_set_source_rgb(cr, dark ? .17 : .98, dark ? .17 : .98, dark ? .18 : .99);
    cairo_fill(cr);
    for (int line = 0; line < 4; ++line) {
        double y = top + 16 + line * 13;
        if (y + 5 > top + h - 6) break;
        rounded(cr, cx - w / 2 + 16, y, (w - 32) * (line == 3 ? .45 : line == 1 ? .9 : .75), 5, 2.5);
        cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .14);
        cairo_fill(cr);
    }
    /* The pill, with the measures of fg_wl_label_paint in src/wayland/card.c. */
    double pill_h = MAX(size + 10, (text * 3 + 1) / 2 + 8), pad = pill_h * 10 / 28, gap = MAX(7, text / 2);
    double inset = MIN(pad - 2, (pill_h - size) / 2 + 3);
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, title);
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_size_new_absolute(text * PANGO_SCALE));
    pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_MEDIUM));
    pango_layout_set_attributes(layout, attrs);
    pango_attr_list_unref(attrs);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_width(layout, (int)(MAX(text, w + 16 - inset - pad - gap - size) * PANGO_SCALE));
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    double pill_w = inset + size + gap + tw + pad, x = cx - pill_w / 2, y = top + h + 10;
    rounded(cr, x + .5, y + .5, pill_w - 1, pill_h - 1, pill_h / 2);
    cairo_set_source_rgba(cr, dark ? .118 : 1, dark ? .118 : 1, dark ? .125 : 1, .82);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .10);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    int factor = gtk_widget_get_scale_factor(widget);
    cairo_surface_t *image = gtk_icon_theme_load_surface(gtk_icon_theme_get_default(), icon, size, factor, NULL,
                                                         GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
    if (image) {
        cairo_set_source_surface(cr, image, x + inset, y + (pill_h - size) / 2);
        cairo_paint(cr);
        cairo_surface_destroy(image);
    }
    cairo_set_source_rgb(cr, dark ? .949 : .114, dark ? .949 : .114, dark ? .969 : .122);
    cairo_move_to(cr, x + inset + size + gap, y + (pill_h - th) / 2);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

static gboolean draw_sample(GtkWidget *widget, cairo_t *cr, GSettings *desktop) {
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    GdkRGBA fg;
    gtk_style_context_get_color(gtk_widget_get_style_context(widget), GTK_STATE_FLAG_NORMAL, &fg);
    gboolean dark = (fg.red + fg.green + fg.blue) / 3 > .5;
    int text = g_settings_get_int(desktop, "overview-title-size"), size = g_settings_get_int(desktop, "overview-icon-size");
    rounded(cr, 0, 0, w, h, 10);
    cairo_clip(cr);
    cairo_pattern_t *sky = cairo_pattern_create_linear(0, 0, w, h);
    cairo_pattern_add_color_stop_rgb(sky, 0, dark ? .16 : .62, dark ? .22 : .74, dark ? .36 : .92);
    cairo_pattern_add_color_stop_rgb(sky, 1, dark ? .30 : .86, dark ? .18 : .70, dark ? .32 : .86);
    cairo_set_source(cr, sky);
    cairo_paint(cr);
    cairo_pattern_destroy(sky);
    double pill = MAX(size + 10, (text * 3 + 1) / 2 + 8), top = 16, tall = MAX(20, h - top - 10 - pill - 14);
    double each = MIN((w - 72) / 2, 250);
    draw_window(widget, cr, w / 2 - each / 2 - 12, top, each, tall, dark, "org.stillo.Terminal", "Terminal", text, size);
    draw_window(widget, cr, w / 2 + each / 2 + 12, top, each, tall, dark, "org.stillo.Settings", "Settings", text, size);
    return TRUE;
}

static char *pixel_text(GtkScale *scale, double value, gpointer data) {
    (void)scale;
    (void)data;
    return g_strdup_printf("%.0f px", value);
}

static GtkWidget *slider(GSettings *desktop, const char *key, double low, double high, double usual, const char *name) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, low, high, 1);
    gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_RIGHT);
    gtk_scale_add_mark(GTK_SCALE(scale), usual, GTK_POS_BOTTOM, NULL);
    gtk_widget_set_size_request(scale, 260, -1);
    g_signal_connect(scale, "format-value", G_CALLBACK(pixel_text), NULL);
    g_settings_bind(desktop, key, gtk_range_get_adjustment(GTK_RANGE(scale)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(scale), name);
    return scale;
}

void fg_overview_section(GtkWidget *body, GSettings *desktop) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (!g_settings_schema_has_key(schema, "overview-title-size") ||
        !g_settings_schema_has_key(schema, "overview-icon-size"))
        return;
    GtkWidget *card = fg_group(body, "Overview");
    GtkWidget *sample = gtk_drawing_area_new();
    gtk_widget_set_size_request(sample, -1, SAMPLE_HEIGHT);
    g_signal_connect(sample, "draw", G_CALLBACK(draw_sample), desktop);
    g_signal_connect_object(desktop, "changed::overview-title-size", G_CALLBACK(gtk_widget_queue_draw), sample,
                            G_CONNECT_SWAPPED);
    g_signal_connect_object(desktop, "changed::overview-icon-size", G_CALLBACK(gtk_widget_queue_draw), sample,
                            G_CONNECT_SWAPPED);
    g_object_set_data_full(G_OBJECT(sample), "fg-title", g_strdup("Overview preview"), g_free);
    atk_object_set_name(gtk_widget_get_accessible(sample), "Overview preview");
    fg_card_add(card, sample);
    fg_row(card, "Window title size", "The names under the windows when you press Super.",
           slider(desktop, "overview-title-size", 11, 32, 13, "Window title size"));
    fg_row(card, "App icon size", "The icon beside each name.",
           slider(desktop, "overview-icon-size", 16, 96, 18, "App icon size"));
}
