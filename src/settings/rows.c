/* Settings and the standalone app windows use the same rows. Only Settings builds a search index. */
#include "settings.h"

void (*fg_row_indexer)(const char *group, const char *title, const char *detail);

GtkWidget *fg_label(const char *text, const char *style) {
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_line_wrap(GTK_LABEL(w), TRUE);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    return w;
}

GtkWidget *fg_group(GtkWidget *body, const char *title) {
    GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_box_pack_start(GTK_BOX(body), section, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(section), fg_label(title, "fg-group-title"), FALSE, FALSE, 0);
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "fg-card");
    gtk_box_pack_start(GTK_BOX(section), card, FALSE, FALSE, 0);
    if (fg_indexing()) g_object_set_data_full(G_OBJECT(card), "fg-group", g_strdup(title), g_free);
    return card;
}

gboolean fg_indexing(void) {
    return fg_row_indexer != NULL;
}

/* ---- Rows that lead with an icon tile, as the Sound page's devices do. ---- */

GtkWidget *fg_tile(const char *icon, const char *tint) {
    GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkStyleContext *style = gtk_widget_get_style_context(tile);
    gtk_style_context_add_class(style, "fg-icon-tile");
    if (tint && g_str_equal(tint, "active"))
        gtk_style_context_add_class(style, "fg-active");
    else if (tint) {
        g_autofree char *name = g_strdup_printf("fg-tint-%s", tint);
        gtk_style_context_add_class(style, name);
        gtk_style_context_add_class(style, "fg-tinted");
    }
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 18);
    gtk_box_pack_start(GTK_BOX(tile), image, TRUE, TRUE, 0);
    return tile;
}

GtkWidget *fg_icon_row(GtkWidget *group, GtkWidget *tile, const char *title, const char *detail,
                       GtkWidget *trailing, gboolean clickable) {
    if (fg_row_indexer) fg_row_indexer(g_object_get_data(G_OBJECT(group), "fg-group"), title, detail);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    if (tile)
        gtk_box_pack_start(GTK_BOX(line), tile, FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *name = fg_label(title, NULL);
    gtk_label_set_line_wrap(GTK_LABEL(name), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    if (detail && *detail)
        gtk_box_pack_start(GTK_BOX(labels), fg_label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    GtkWidget *main = line, *row;
    if (clickable) {
        main = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(main), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(main), "fg-choice");
        gtk_container_add(GTK_CONTAINER(main), line);
        g_autofree char *spoken = detail && *detail ? g_strdup_printf("%s, %s", title, detail) : g_strdup(title);
        atk_object_set_name(gtk_widget_get_accessible(main), spoken);
    } else {
        gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    }
    if (trailing) {
        gtk_widget_set_valign(trailing, GTK_ALIGN_CENTER);
        if (clickable) {
            row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-icon-row");
            gtk_box_pack_start(GTK_BOX(row), main, TRUE, TRUE, 0);
            gtk_widget_set_margin_end(trailing, 15);
            gtk_widget_set_margin_start(trailing, 6);
            gtk_box_pack_end(GTK_BOX(row), trailing, FALSE, FALSE, 0);
        } else {
            gtk_box_pack_end(GTK_BOX(line), trailing, FALSE, FALSE, 0);
            row = line;
        }
    } else {
        row = main;
    }
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup(title), g_free);
    if (trailing)
        g_object_set_data(G_OBJECT(row), "fg-control", trailing);
    fg_card_add(group, row);
    return main;
}

GtkWidget *fg_chevron(void) {
    GtkWidget *w = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "fg-chevron");
    return w;
}

void fg_row(GtkWidget *group, const char *title, const char *detail, GtkWidget *control) {
    if (fg_row_indexer) fg_row_indexer(g_object_get_data(G_OBJECT(group), "fg-group"), title, detail);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-row");
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup(title), g_free);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(labels), fg_label(title, NULL), FALSE, FALSE, 0);
    if (detail)
        gtk_box_pack_start(GTK_BOX(labels), fg_label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), labels, TRUE, TRUE, 0);
    if (control) {
        gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
        /* A labelled button keeps its verb and gains the row's subject ("Forget StilloLab"). */
        const char *verb = GTK_IS_BUTTON(control) && !GTK_IS_TOGGLE_BUTTON(control)
                               ? gtk_button_get_label(GTK_BUTTON(control)) : NULL;
        g_autofree char *name = verb && *verb && title && *title ? g_strdup_printf("%s %s", verb, title)
                                : g_strdup(verb && *verb ? verb : title);
        atk_object_set_name(gtk_widget_get_accessible(control), name);
        g_object_set_data(G_OBJECT(row), "fg-control", control);
        gtk_box_pack_end(GTK_BOX(row), control, FALSE, FALSE, 0);
    }
    fg_card_add(group, row);
}

/* Adds a row of any kind to a card, below a separator when it is not the first. */
void fg_card_add(GtkWidget *group, GtkWidget *row) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(group));
    if (rows)
        gtk_box_pack_start(GTK_BOX(group), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    g_list_free(rows);
    gtk_box_pack_start(GTK_BOX(group), row, FALSE, FALSE, 0);
}

void fg_error(const char *message) {
    if (!fg_settings_window)
        return;
    GtkWidget *dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

GtkWidget *fg_check(gboolean shown) {
    GtkWidget *w = gtk_image_new_from_icon_name("object-select-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "fg-check");
    gtk_widget_set_opacity(w, shown ? 1 : 0);
    return w;
}
