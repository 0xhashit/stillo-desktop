/* The color theme picker on the Appearance page: a small window drawn in each theme's own colors, in the light or
 * dark version the desktop shows now. A click writes org.stillo.desktop color-theme; the shell does the rest. */
#include "settings.h"
#include "../core/palette.h"

enum { ART_WIDTH = 104, ART_HEIGHT = 68 };

typedef struct {
    GSettings *desktop, *interface;
    GtkWidget *buttons[G_N_ELEMENTS(fg_palettes)], *arts[G_N_ELEMENTS(fg_palettes)];
} Picker;

static gboolean dark_now(Picker *k) {
    if (!k->interface) return TRUE;
    g_autofree char *scheme = g_settings_get_string(k->interface, "color-scheme");
    return !g_str_equal(scheme, "prefer-light");
}

static const FgPalette *chosen(Picker *k) {
    g_autofree char *id = g_settings_get_string(k->desktop, "color-theme");
    return fg_palette_find(id);
}

static void tone(cairo_t *cr, const FgPalette *p, gboolean dark, FgTone t, double alpha) {
    double c[3];
    fg_rgb_parts(fg_palette_rgb(p, dark, t), c);
    cairo_set_source_rgba(cr, c[0], c[1], c[2], alpha);
}

static void box(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

/* A window in miniature: sidebar with a selected row, lines of text and a button. */
static gboolean draw(GtkWidget *art, cairo_t *cr, gpointer data) {
    Picker *k = data;
    const FgPalette *p = g_object_get_data(G_OBJECT(art), "palette");
    gboolean dark = dark_now(k);
    double w = gtk_widget_get_allocated_width(art), h = gtk_widget_get_allocated_height(art);
    if (p == chosen(k)) {
        box(cr, 1.25, 1.25, w - 2.5, h - 2.5, 11);
        tone(cr, p, dark, FG_TONE_ACCENT, 1);
        cairo_set_line_width(cr, 2.5);
        cairo_stroke(cr);
    }
    cairo_save(cr);
    box(cr, 5, 5, w - 10, h - 10, 7.5);
    cairo_clip(cr);
    tone(cr, p, dark, FG_TONE_VIEW, 1);
    cairo_paint(cr);
    double side = 5 + 30;
    tone(cr, p, dark, FG_TONE_SURFACE, 1);
    cairo_rectangle(cr, 0, 0, side, h);
    cairo_fill(cr);
    tone(cr, p, dark, FG_TONE_ACCENT, 1);
    box(cr, 9, 11, side - 13, 8, 3);
    cairo_fill(cr);
    tone(cr, p, dark, FG_TONE_MUTED, 0.55);
    for (int i = 0; i < 2; i++) {
        box(cr, 11, 25 + i * 9, side - 19, 3, 1.5);
        cairo_fill(cr);
    }
    tone(cr, p, dark, FG_TONE_INK, 0.85);
    box(cr, side + 8, 13, 30, 4, 2);
    cairo_fill(cr);
    tone(cr, p, dark, FG_TONE_MUTED, 0.6);
    box(cr, side + 8, 23, w - side - 24, 3, 1.5);
    cairo_fill(cr);
    box(cr, side + 8, 30, w - side - 34, 3, 1.5);
    cairo_fill(cr);
    tone(cr, p, dark, FG_TONE_ACCENT, 1);
    box(cr, w - 37, h - 23, 24, 10, 4);
    cairo_fill(cr);
    tone(cr, p, dark, FG_TONE_ON_ACCENT, 0.95);
    box(cr, w - 31, h - 19.25, 12, 2.5, 1.25);
    cairo_fill(cr);
    cairo_restore(cr);
    box(cr, 5.5, 5.5, w - 11, h - 11, 7);
    tone(cr, p, dark, FG_TONE_BORDER, 1);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return FALSE;
}

static void refresh(Picker *k) {
    const FgPalette *now = chosen(k);
    for (gsize i = 0; i < G_N_ELEMENTS(fg_palettes); i++) {
        gtk_widget_queue_draw(k->arts[i]);
        AtkObject *a = gtk_widget_get_accessible(k->buttons[i]);
        g_autofree char *name = g_strdup_printf("%s color theme%s", fg_palettes[i].name,
                                                &fg_palettes[i] == now ? ", in use" : "");
        atk_object_set_name(a, name);
    }
}

static void clicked(GtkButton *button, Picker *k) {
    const FgPalette *p = g_object_get_data(G_OBJECT(button), "palette");
    if (p != chosen(k)) g_settings_set_string(k->desktop, "color-theme", p->id);
}

static void setting_changed(GSettings *s, const char *key, GtkWidget *grid) {
    (void)s;
    (void)key;
    refresh(g_object_get_data(G_OBJECT(grid), "picker"));
}

void fg_color_themes(GtkWidget *card, GSettings *desktop, GSettings *interface) {
    if (!desktop) return;
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (!g_settings_schema_has_key(schema, "color-theme")) return;
    fg_row(card, "Color theme", "Colors Stillo and its apps. Each theme has a light and a dark version.", NULL);
    Picker *k = g_new0(Picker, 1);
    k->desktop = desktop; /* both live as long as Settings */
    k->interface = interface;
    GtkWidget *grid = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(grid), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(grid), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(grid), 3); /* seven themes read best as four and three */
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(grid), 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(grid), "fg-color-themes");
    g_object_set_data_full(G_OBJECT(grid), "picker", k, g_free);
    for (gsize i = 0; i < G_N_ELEMENTS(fg_palettes); i++) {
        gpointer palette = (gpointer)&fg_palettes[i];
        GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4), *art = gtk_drawing_area_new();
        gtk_widget_set_size_request(art, ART_WIDTH, ART_HEIGHT);
        gtk_widget_set_halign(art, GTK_ALIGN_CENTER);
        g_object_set_data(G_OBJECT(art), "palette", palette);
        g_signal_connect(art, "draw", G_CALLBACK(draw), k);
        GtkWidget *caption = gtk_label_new(fg_palettes[i].name);
        gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-bg-caption");
        gtk_box_pack_start(GTK_BOX(column), art, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(column), caption, FALSE, FALSE, 0);
        GtkWidget *button = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-bg-choice");
        gtk_container_add(GTK_CONTAINER(button), column);
        g_object_set_data(G_OBJECT(button), "palette", palette);
        g_signal_connect(button, "clicked", G_CALLBACK(clicked), k);
        k->arts[i] = art;
        k->buttons[i] = button;
        gtk_container_add(GTK_CONTAINER(grid), button);
        gtk_widget_set_can_focus(gtk_widget_get_parent(button), FALSE); /* Tab goes to the button itself */
    }
    refresh(k);
    g_signal_connect_object(desktop, "changed::color-theme", G_CALLBACK(setting_changed), grid, 0);
    if (interface) g_signal_connect_object(interface, "changed::color-scheme", G_CALLBACK(setting_changed), grid, 0);
    gtk_box_pack_start(GTK_BOX(card), grid, FALSE, FALSE, 0);
}
