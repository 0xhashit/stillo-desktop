#include "settings.h"

/* Settings > Appearance > Fonts: the interface and monospace fonts, each a family list shown in its
 * own typeface plus a size. Families come from a short list of good interface fonts that are installed,
 * the current choice, and "Other…", which opens the full font chooser. */

static const char *const interface_families[] = {
    "Inter", "Cantarell", "Noto Sans", "IBM Plex Sans", "Source Sans 3", "Open Sans", "Roboto", "Ubuntu",
    "Fira Sans", "Lato", "Adwaita Sans", "DejaVu Sans", "Liberation Sans", NULL};
static const char *const monospace_families[] = {
    "DejaVu Sans Mono", "JetBrains Mono", "Fira Code", "Fira Mono", "Source Code Pro", "IBM Plex Mono",
    "Noto Sans Mono", "Cascadia Code", "Hack", "Ubuntu Mono", "Adwaita Mono", "Liberation Mono", NULL};

#define OTHER "\x01other"

typedef struct {
    GSettings *interface;
    const char *key;       // font-name or monospace-font-name
    const char *companion; // a key that follows the same family and size, or NULL
    gboolean monospace;
    GtkWidget *family, *size;
    gulong watch;
    gboolean updating;
} FontRow;

static GHashTable *installed_families(GtkWidget *widget) {
    GHashTable *names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    PangoFontFamily **families = NULL;
    int count = 0;
    pango_context_list_families(gtk_widget_get_pango_context(widget), &families, &count);
    for (int i = 0; i < count; i++) g_hash_table_add(names, g_strdup(pango_font_family_get_name(families[i])));
    g_free(families);
    return names;
}

static PangoFontDescription *current(FontRow *row) {
    g_autofree char *name = g_settings_get_string(row->interface, row->key);
    PangoFontDescription *font = pango_font_description_from_string(name);
    if (!pango_font_description_get_family(font))
        pango_font_description_set_family(font, row->monospace ? "Monospace" : "Sans");
    if (pango_font_description_get_size(font) <= 0) pango_font_description_set_size(font, 10 * PANGO_SCALE);
    return font;
}

static void store(FontRow *row, const char *family, double size) {
    PangoFontDescription *font = pango_font_description_new();
    pango_font_description_set_family(font, family);
    pango_font_description_set_size(font, (int)(size * PANGO_SCALE + 0.5));
    g_autofree char *name = pango_font_description_to_string(font);
    pango_font_description_free(font);
    row->updating = TRUE; // our own change needs no refill
    g_settings_set_string(row->interface, row->key, name);
    if (row->companion) g_settings_set_string(row->interface, row->companion, name);
    row->updating = FALSE;
}

/* Each family name is drawn in its own typeface, like a font menu. */
static void draw_in_family(GtkCellLayout *layout, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                           gpointer data) {
    (void)layout;
    (void)data;
    g_autofree char *id = NULL;
    gtk_tree_model_get(model, iter, 1, &id, -1);
    g_object_set(cell, "family", id && g_strcmp0(id, OTHER) != 0 ? id : NULL, "family-set",
                 id && g_strcmp0(id, OTHER) != 0, NULL);
}

static void fill(FontRow *row) {
    row->updating = TRUE;
    GtkComboBoxText *box = GTK_COMBO_BOX_TEXT(row->family);
    gtk_combo_box_text_remove_all(box);
    PangoFontDescription *font = current(row);
    const char *chosen = pango_font_description_get_family(font);
    GHashTable *installed = installed_families(row->family);
    const char *const *list = row->monospace ? monospace_families : interface_families;
    gboolean listed = FALSE;
    for (int i = 0; list[i]; i++) {
        if (!g_hash_table_contains(installed, list[i])) continue;
        g_autofree char *label = i == 0 && !row->monospace ? g_strdup_printf("%s (default)", list[i]) : NULL;
        gtk_combo_box_text_append(box, list[i], label ? label : list[i]);
        listed |= g_str_equal(list[i], chosen);
    }
    if (!listed) gtk_combo_box_text_append(box, chosen, chosen);
    gtk_combo_box_text_append(box, OTHER, "Other…");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), chosen);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(row->size), pango_font_description_get_size(font) / (double)PANGO_SCALE);
    g_hash_table_unref(installed);
    pango_font_description_free(font);
    row->updating = FALSE;
}

static gboolean only_monospace(const PangoFontFamily *family, const PangoFontFace *face, gpointer data) {
    (void)face;
    (void)data;
    return pango_font_family_is_monospace((PangoFontFamily *)family);
}

static void choose_other(FontRow *row) {
    GtkWidget *dialog = gtk_font_chooser_dialog_new(row->monospace ? "Monospace Font" : "Interface Font",
                                                    fg_settings_window);
    gtk_font_chooser_set_level(GTK_FONT_CHOOSER(dialog), GTK_FONT_CHOOSER_LEVEL_FAMILY);
    if (row->monospace) gtk_font_chooser_set_filter_func(GTK_FONT_CHOOSER(dialog), only_monospace, NULL, NULL);
    PangoFontDescription *font = current(row);
    gtk_font_chooser_set_font_desc(GTK_FONT_CHOOSER(dialog), font);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        PangoFontFamily *family = gtk_font_chooser_get_font_family(GTK_FONT_CHOOSER(dialog));
        if (family)
            store(row, pango_font_family_get_name(family), pango_font_description_get_size(font) / (double)PANGO_SCALE);
    }
    pango_font_description_free(font);
    gtk_widget_destroy(dialog);
    fill(row);
}

static void family_changed(GtkComboBox *box, FontRow *row) {
    if (row->updating) return;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id) return;
    if (g_str_equal(id, OTHER)) {
        choose_other(row);
        return;
    }
    store(row, id, gtk_spin_button_get_value(GTK_SPIN_BUTTON(row->size)));
}

static void size_changed(GtkSpinButton *spin, FontRow *row) {
    if (row->updating) return;
    PangoFontDescription *font = current(row);
    store(row, pango_font_description_get_family(font), gtk_spin_button_get_value(spin));
    pango_font_description_free(font);
}

static void key_changed(GSettings *settings, const char *key, FontRow *row) {
    (void)settings;
    (void)key;
    if (!row->updating) fill(row);
}

static void row_destroyed(GtkWidget *widget, FontRow *row) {
    (void)widget;
    g_signal_handler_disconnect(row->interface, row->watch);
    g_object_unref(row->interface);
    g_free(row);
}

static void font_row(GtkWidget *group, GSettings *interface, const char *title, const char *detail, const char *key,
                     const char *companion, gboolean monospace) {
    FontRow *row = g_new0(FontRow, 1);
    row->interface = g_object_ref(interface);
    row->key = key;
    row->companion = companion;
    row->monospace = monospace;
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    row->family = gtk_combo_box_text_new();
    GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(row->family));
    if (cells) gtk_cell_layout_set_cell_data_func(GTK_CELL_LAYOUT(row->family), cells->data, draw_in_family, NULL, NULL);
    g_list_free(cells);
    row->size = gtk_spin_button_new_with_range(7, 24, 0.5);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(row->size), 1);
    atk_object_set_name(gtk_widget_get_accessible(row->family), title);
    g_autofree char *size_name = g_strdup_printf("%s size", title);
    atk_object_set_name(gtk_widget_get_accessible(row->size), size_name);
    gtk_widget_set_tooltip_text(row->size, "Size in points");
    gtk_box_pack_start(GTK_BOX(controls), row->family, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), row->size, FALSE, FALSE, 0);
    fill(row);
    g_signal_connect(row->family, "changed", G_CALLBACK(family_changed), row);
    g_signal_connect(row->size, "value-changed", G_CALLBACK(size_changed), row);
    g_autofree char *signal = g_strconcat("changed::", key, NULL);
    row->watch = g_signal_connect(interface, signal, G_CALLBACK(key_changed), row);
    g_signal_connect(controls, "destroy", G_CALLBACK(row_destroyed), row);
    fg_row(group, title, detail, controls);
}

void fg_font_rows(GtkWidget *group, GSettings *interface) {
    font_row(group, interface, "Interface font", "Used by Stillo, Settings and apps.", "font-name",
             "document-font-name", FALSE);
    font_row(group, interface, "Monospace font", "Used by Terminal and code editors.", "monospace-font-name", NULL,
             TRUE);
}
