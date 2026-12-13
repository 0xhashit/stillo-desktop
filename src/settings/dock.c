#include "settings.h"
#include "pinned-apps.h"
#include <string.h>

static GSettings *dock;

static void pinned_changed(GSettings *source, const char *key, gpointer data) {
    (void)source; (void)key; (void)data;
    if (fg_settings_page == DOCK) fg_refresh_later();
}

static void move_pinned(const char *id, int delta) {
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    guint count = g_strv_length(ids);
    for (guint i = 0; i < count; i++) {
        if (!g_str_equal(ids[i], id)) continue;
        if (delta == 0) {
            g_free(ids[i]);
            memmove(&ids[i], &ids[i + 1], (count - i) * sizeof(char *));
        } else {
            int j = (int)i + delta;
            if (j < 0 || j >= (int)count) return;
            char *swap = ids[i];
            ids[i] = ids[j];
            ids[j] = swap;
        }
        g_settings_set_strv(dock, "pinned-apps", (const char *const *)ids);
        return;
    }
}

static void up(GtkMenuItem *item, gpointer data) { (void)item; move_pinned(data, -1); }
static void down(GtkMenuItem *item, gpointer data) { (void)item; move_pinned(data, 1); }
static void unpin(GtkWidget *w, gpointer data) { (void)w; move_pinned(data, 0); }

/* Moves a pinned app to another place, for a drop. */
static void place_pinned(const char *id, int target) {
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    guint count = g_strv_length(ids);
    int from = -1;
    for (guint i = 0; i < count; i++)
        if (g_str_equal(ids[i], id))
            from = (int)i;
    if (from < 0)
        return;
    if (target > from)
        target--; /* the gap it leaves */
    if (target == from || target < 0 || target >= (int)count)
        return;
    char *moving = ids[from];
    if (target < from)
        memmove(&ids[target + 1], &ids[target], (from - target) * sizeof(char *));
    else
        memmove(&ids[from], &ids[from + 1], (target - from) * sizeof(char *));
    ids[target] = moving;
    g_settings_set_strv(dock, "pinned-apps", (const char *const *)ids);
}

static void add_app(const char *id) {
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    if (g_strv_contains((const char *const *)ids, id)) return;
    guint count = g_strv_length(ids);
    ids = g_renew(char *, ids, count + 2);
    ids[count] = g_strdup(id);
    ids[count + 1] = NULL;
    g_settings_set_strv(dock, "pinned-apps", (const char *const *)ids);
}

static gint by_name(gconstpointer a, gconstpointer b) {
    return g_utf8_collate(g_app_info_get_display_name((GAppInfo *)a), g_app_info_get_display_name((GAppInfo *)b));
}

/* An app that is not installed is named from its desktop ID: org.xfce.mousepad.desktop reads Mousepad. */
static char *id_title(const char *id) {
    g_autofree char *base = g_strdup(id);
    if (g_str_has_suffix(base, ".desktop"))
        base[strlen(base) - 8] = '\0';
    const char *last = strrchr(base, '.');
    const char *word = last ? last + 1 : base;
    char *title = g_strdup(word);
    if (*title)
        title[0] = g_ascii_toupper(title[0]);
    return title;
}

/* ---- Dragging pinned apps into order. ---- */

static const GtkTargetEntry pinned_target[] = {{"application/x-stillo-pinned", GTK_TARGET_SAME_APP, 0}};

static void drag_begin(GtkWidget *row, GdkDragContext *context, gpointer data) {
    (void)data;
    GtkWidget *icon = g_object_get_data(G_OBJECT(row), "icon");
    if (icon && gtk_image_get_storage_type(GTK_IMAGE(icon)) == GTK_IMAGE_GICON) {
        GIcon *gicon = NULL;
        gtk_image_get_gicon(GTK_IMAGE(icon), &gicon, NULL);
        if (gicon)
            gtk_drag_set_icon_gicon(context, gicon, 16, 16);
    }
}
static void drag_get(GtkWidget *row, GdkDragContext *context, GtkSelectionData *data, guint info, guint time,
                     gpointer user) {
    (void)context; (void)info; (void)time; (void)user;
    const char *id = g_object_get_data(G_OBJECT(row), "app-id");
    gtk_selection_data_set(data, gtk_selection_data_get_target(data), 8, (const guchar *)id, (int)strlen(id));
}
static void unmark(GtkWidget *row) {
    gtk_style_context_remove_class(gtk_widget_get_style_context(row), "fg-drop-above");
    gtk_style_context_remove_class(gtk_widget_get_style_context(row), "fg-drop-below");
}
static gboolean drag_motion(GtkWidget *row, GdkDragContext *context, int x, int y, guint time, gpointer data) {
    (void)x; (void)data;
    gboolean below = y > gtk_widget_get_allocated_height(row) / 2;
    unmark(row);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), below ? "fg-drop-below" : "fg-drop-above");
    gdk_drag_status(context, GDK_ACTION_MOVE, time);
    return TRUE;
}
static void drag_leave(GtkWidget *row, GdkDragContext *context, guint time, gpointer data) {
    (void)context; (void)time; (void)data;
    unmark(row);
}
static void drag_received(GtkWidget *row, GdkDragContext *context, int x, int y, GtkSelectionData *data, guint info,
                          guint time, gpointer user) {
    (void)x; (void)info; (void)user;
    unmark(row);
    int length = gtk_selection_data_get_length(data);
    if (length > 0) {
        g_autofree char *id = g_strndup((const char *)gtk_selection_data_get_data(data), length);
        int index = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "index"));
        place_pinned(id, index + (y > gtk_widget_get_allocated_height(row) / 2));
    }
    gtk_drag_finish(context, length > 0, FALSE, time);
}

static void free_id(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static void row_menu(GtkButton *button, gpointer data) {
    const char *id = data;
    int index = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "index"));
    int count = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "count"));
    GtkWidget *menu = gtk_menu_new();
    struct { const char *label; GCallback callback; gboolean on; } items[] = {
        {"Move Up", G_CALLBACK(up), index > 0},
        {"Move Down", G_CALLBACK(down), index + 1 < count},
        {fg_pinned_is_divider(id) ? "Remove Divider" : "Remove from Dock", G_CALLBACK(unpin), TRUE}};
    for (guint i = 0; i < G_N_ELEMENTS(items); i++) {
        GtkWidget *item = gtk_menu_item_new_with_label(items[i].label);
        gtk_widget_set_sensitive(item, items[i].on);
        g_signal_connect_data(item, "activate", items[i].callback, g_strdup(id), free_id, 0);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(button), NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(button), GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, NULL);
}

/* App groups: a divider row reads as a thin line between groups, and moves like an app. */
static GtkWidget *divider_row(const char *id, int index, int count) {
    GtkWidget *row = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(row), FALSE);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    gtk_container_add(GTK_CONTAINER(row), line);
    GtkWidget *handle = gtk_image_new_from_icon_name("list-drag-handle-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(handle), "fg-drag-handle");
    gtk_box_pack_start(GTK_BOX(line), handle, FALSE, FALSE, 0);
    GtkWidget *rule = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_style_context_add_class(gtk_widget_get_style_context(rule), "fg-group-rule");
    gtk_widget_set_size_request(rule, 32, -1);
    gtk_widget_set_valign(rule, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(line), rule, FALSE, FALSE, 0);
    gboolean shown = g_settings_get_boolean(dock, "groups");
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *name = gtk_label_new("Group divider");
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    if (!shown) {
        GtkWidget *detail = gtk_label_new("Hidden while App groups is off.");
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(detail), "fg-detail");
        gtk_box_pack_start(GTK_BOX(labels), detail, FALSE, FALSE, 0);
        gtk_widget_set_opacity(rule, 0.45);
    }
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    GtkWidget *more = gtk_button_new_from_icon_name("view-more-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(more), GTK_RELIEF_NONE);
    gtk_widget_set_valign(more, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(more), "Options for this group divider");
    g_object_set_data(G_OBJECT(more), "index", GINT_TO_POINTER(index));
    g_object_set_data(G_OBJECT(more), "count", GINT_TO_POINTER(count));
    g_signal_connect_data(more, "clicked", G_CALLBACK(row_menu), g_strdup(id), free_id, 0);
    gtk_box_pack_end(GTK_BOX(line), more, FALSE, FALSE, 0);
    GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(remove), GTK_RELIEF_NONE);
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(remove, "Remove divider");
    atk_object_set_name(gtk_widget_get_accessible(remove), "Remove group divider");
    g_signal_connect_data(remove, "clicked", G_CALLBACK(unpin), g_strdup(id), free_id, 0);
    gtk_box_pack_end(GTK_BOX(line), remove, FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(row), "app-id", g_strdup(id), g_free);
    g_object_set_data(G_OBJECT(row), "index", GINT_TO_POINTER(index));
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup("Group divider"), g_free);
    gtk_drag_source_set(row, GDK_BUTTON1_MASK, pinned_target, 1, GDK_ACTION_MOVE);
    gtk_drag_dest_set(row, GTK_DEST_DEFAULT_DROP, pinned_target, 1, GDK_ACTION_MOVE);
    g_signal_connect(row, "drag-data-get", G_CALLBACK(drag_get), NULL);
    g_signal_connect(row, "drag-motion", G_CALLBACK(drag_motion), NULL);
    g_signal_connect(row, "drag-leave", G_CALLBACK(drag_leave), NULL);
    g_signal_connect(row, "drag-data-received", G_CALLBACK(drag_received), NULL);
    return row;
}

static void add_divider(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    g_autofree char *divider = fg_pinned_new_divider(ids);
    add_app(divider);
}

static GtkWidget *pinned_row(const char *id, int index, int count) {
    if (fg_pinned_is_divider(id)) return divider_row(id, index, count);
    g_autoptr(GDesktopAppInfo) app = fg_resolve_pinned(id);
    GtkWidget *row = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(row), FALSE);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    gtk_container_add(GTK_CONTAINER(row), line);
    GtkWidget *handle = gtk_image_new_from_icon_name("list-drag-handle-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(handle), "fg-drag-handle");
    gtk_box_pack_start(GTK_BOX(line), handle, FALSE, FALSE, 0);
    GIcon *gicon = app ? g_app_info_get_icon(G_APP_INFO(app)) : NULL;
    GtkWidget *icon = gicon ? gtk_image_new_from_gicon(gicon, GTK_ICON_SIZE_DND)
                            : gtk_image_new_from_icon_name("application-x-executable-symbolic", GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 32);
    if (!app)
        gtk_widget_set_opacity(icon, 0.45);
    gtk_box_pack_start(GTK_BOX(line), icon, FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    g_autofree char *guessed = app ? NULL : id_title(id);
    GtkWidget *name = gtk_label_new(app ? g_app_info_get_display_name(G_APP_INFO(app)) : guessed);
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    if (!app) {
        GtkWidget *detail = gtk_label_new("Not installed, so the dock skips it.");
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_label_set_line_wrap(GTK_LABEL(detail), TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(detail), "fg-detail");
        gtk_box_pack_start(GTK_BOX(labels), detail, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    GtkWidget *more = gtk_button_new_from_icon_name("view-more-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(more), GTK_RELIEF_NONE);
    gtk_widget_set_valign(more, GTK_ALIGN_CENTER);
    g_autofree char *spoken = g_strdup_printf("Options for %s", gtk_label_get_text(GTK_LABEL(name)));
    atk_object_set_name(gtk_widget_get_accessible(more), spoken);
    g_object_set_data(G_OBJECT(more), "index", GINT_TO_POINTER(index));
    g_object_set_data(G_OBJECT(more), "count", GINT_TO_POINTER(count));
    g_signal_connect_data(more, "clicked", G_CALLBACK(row_menu), g_strdup(id), free_id, 0);
    gtk_box_pack_end(GTK_BOX(line), more, FALSE, FALSE, 0);
    GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(remove), GTK_RELIEF_NONE);
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(remove, "Remove from Dock");
    g_autofree char *unpin_name = g_strdup_printf("Unpin %s", gtk_label_get_text(GTK_LABEL(name)));
    atk_object_set_name(gtk_widget_get_accessible(remove), unpin_name);
    g_signal_connect_data(remove, "clicked", G_CALLBACK(unpin), g_strdup(id), free_id, 0);
    gtk_box_pack_end(GTK_BOX(line), remove, FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(row), "app-id", g_strdup(id), g_free);
    g_object_set_data(G_OBJECT(row), "index", GINT_TO_POINTER(index));
    g_object_set_data(G_OBJECT(row), "icon", icon);
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup(gtk_label_get_text(GTK_LABEL(name))), g_free);
    gtk_drag_source_set(row, GDK_BUTTON1_MASK, pinned_target, 1, GDK_ACTION_MOVE);
    gtk_drag_dest_set(row, GTK_DEST_DEFAULT_DROP, pinned_target, 1, GDK_ACTION_MOVE);
    g_signal_connect(row, "drag-begin", G_CALLBACK(drag_begin), NULL);
    g_signal_connect(row, "drag-data-get", G_CALLBACK(drag_get), NULL);
    g_signal_connect(row, "drag-motion", G_CALLBACK(drag_motion), NULL);
    g_signal_connect(row, "drag-leave", G_CALLBACK(drag_leave), NULL);
    g_signal_connect(row, "drag-data-received", G_CALLBACK(drag_received), NULL);
    return row;
}

/* ---- Adding an app: a searchable list of installed apps with their icons. ---- */

static void picked(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    const char *id = g_object_get_data(G_OBJECT(row), "app-id");
    gtk_widget_hide(data);
    if (id)
        add_app(id);
}
static gboolean picker_filter(GtkListBoxRow *row, gpointer data) {
    const char *query = gtk_entry_get_text(GTK_ENTRY(data));
    return !*query || g_str_match_string(query, g_object_get_data(G_OBJECT(row), "name"), TRUE);
}
static void picker_search(GtkSearchEntry *entry, gpointer list) {
    (void)entry;
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
}
static void open_picker(GtkButton *button, gpointer data) {
    (void)data;
    GtkWidget *popover = gtk_popover_new(GTK_WIDGET(button));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    GtkWidget *entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Search apps");
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, 300, 340);
    GtkWidget *list = gtk_list_box_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(list), "fg-app-picker");
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    GList *apps = g_list_sort(g_app_info_get_all(), by_name);
    for (GList *p = apps; p; p = p->next) {
        GAppInfo *app = p->data;
        const char *id = g_app_info_get_id(app);
        if (!id || !g_app_info_should_show(app) || g_strv_contains((const char *const *)ids, id)) continue;
        GtkWidget *row = gtk_list_box_row_new(), *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GIcon *gicon = g_app_info_get_icon(app);
        GtkWidget *icon = gicon ? gtk_image_new_from_gicon(gicon, GTK_ICON_SIZE_LARGE_TOOLBAR)
                                : gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_LARGE_TOOLBAR);
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 24);
        gtk_box_pack_start(GTK_BOX(line), icon, FALSE, FALSE, 0);
        GtkWidget *name = gtk_label_new(g_app_info_get_display_name(app));
        gtk_label_set_xalign(GTK_LABEL(name), 0);
        gtk_box_pack_start(GTK_BOX(line), name, TRUE, TRUE, 0);
        gtk_container_add(GTK_CONTAINER(row), line);
        g_object_set_data_full(G_OBJECT(row), "app-id", g_strdup(id), g_free);
        g_object_set_data_full(G_OBJECT(row), "name", g_strdup(g_app_info_get_display_name(app)), g_free);
        gtk_container_add(GTK_CONTAINER(list), row);
    }
    g_list_free_full(apps, g_object_unref);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(list), picker_filter, entry, NULL);
    g_signal_connect(entry, "search-changed", G_CALLBACK(picker_search), list);
    g_signal_connect(list, "row-activated", G_CALLBACK(picked), popover);
    gtk_container_add(GTK_CONTAINER(popover), box);
    gtk_widget_show_all(box);
    gtk_popover_popup(GTK_POPOVER(popover));
    gtk_widget_grab_focus(entry);
}

static void pinned_list(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Pinned apps");
    g_auto(GStrv) ids = g_settings_get_strv(dock, "pinned-apps");
    guint count = g_strv_length(ids);
    for (guint i = 0; i < count; i++)
        fg_card_add(card, pinned_row(ids[i], (int)i, (int)count));
    if (!count) fg_row(card, "No pinned apps", "Open apps still appear in the dock while they run.", NULL);
    GtkWidget *add = gtk_button_new_with_label("Add App…");
    g_signal_connect(add, "clicked", G_CALLBACK(open_picker), NULL);
    GtkWidget *buttons = add;
    if (g_settings_get_boolean(dock, "groups")) {
        buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *divider = gtk_button_new_with_label("Add Divider");
        g_signal_connect(divider, "clicked", G_CALLBACK(add_divider), NULL);
        gtk_box_pack_start(GTK_BOX(buttons), divider, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(buttons), add, FALSE, FALSE, 0);
    }
    fg_row(card, "Drag apps to change their order",
           g_settings_get_boolean(dock, "groups")
               ? "Drag a divider between apps to start a group. In the dock, an icon's menu offers Start New Group Here."
               : "You can also drag icons in the dock itself, or choose Pin to Dock in an icon's menu.",
           buttons);
}

/* ---- Position: three small screens with the dock on their edge. ---- */

static void edge_toggled(GtkToggleButton *button, gpointer data) {
    if (gtk_toggle_button_get_active(button))
        g_settings_set_string(dock, "edge", data);
}

static GtkWidget *edge_choice(GtkWidget *group, const char *edge, const char *title, const char *current) {
    GtkWidget *button = group ? gtk_radio_button_new_from_widget(GTK_RADIO_BUTTON(group)) : gtk_radio_button_new(NULL);
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-thumb");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *screen = gtk_box_new(g_str_equal(edge, "bottom") ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(screen), "fg-thumb-screen");
    gtk_widget_set_size_request(screen, 118, 74);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "fg-thumb-dock");
    if (g_str_equal(edge, "bottom")) {
        gtk_widget_set_size_request(bar, 60, 8);
        gtk_widget_set_halign(bar, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_bottom(bar, 5);
        gtk_box_pack_end(GTK_BOX(screen), bar, FALSE, FALSE, 0);
    } else {
        gtk_widget_set_size_request(bar, 8, 44);
        gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_start(bar, 5);
        gtk_widget_set_margin_end(bar, 5);
        if (g_str_equal(edge, "left"))
            gtk_box_pack_start(GTK_BOX(screen), bar, FALSE, FALSE, 0);
        else
            gtk_box_pack_end(GTK_BOX(screen), bar, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), screen, FALSE, FALSE, 0);
    GtkWidget *caption = gtk_label_new(title);
    gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-bg-caption");
    gtk_box_pack_start(GTK_BOX(box), caption, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), box);
    g_autofree char *spoken = g_strdup_printf("Dock on the %s", title);
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), g_strcmp0(current, edge) == 0);
    g_signal_connect(button, "toggled", G_CALLBACK(edge_toggled), (gpointer)edge);
    return button;
}


static void visibility_toggled(GtkToggleButton *button, GSettings *dock) {
    if (!gtk_toggle_button_get_active(button)) return;
    const char *mode = g_object_get_data(G_OBJECT(button), "fg-mode");
    g_autofree char *now = g_settings_get_string(dock, "visibility");
    if (g_strcmp0(now, mode) != 0) g_settings_set_string(dock, "visibility", mode);
}

static void visibility_changed(GSettings *dock, const char *key, GtkWidget *buttons) {
    g_autofree char *mode = g_settings_get_string(dock, key);
    GList *children = gtk_container_get_children(GTK_CONTAINER(buttons));
    for (GList *p = children; p; p = p->next)
        if (g_strcmp0(g_object_get_data(G_OBJECT(p->data), "fg-mode"), mode) == 0)
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->data), TRUE);
    g_list_free(children);
}

static char *format_delay(GtkScale *scale, double value, gpointer data) {
    (void)scale; (void)data;
    return value < 1000 ? g_strdup_printf("%.0f ms", value) : g_strdup_printf("%.1f s", value / 1000);
}

/* The delay matters only while the dock hides itself. */
static gboolean hiding_mode(GValue *value, GVariant *variant, gpointer data) {
    (void)data;
    g_value_set_boolean(value, g_strcmp0(g_variant_get_string(variant, NULL), "always") != 0);
    return TRUE;
}

static GtkWidget *size_slider(const char *key, double low, double high, double step, const char *name) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, low, high, step);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_scale_add_mark(GTK_SCALE(scale), low, GTK_POS_BOTTOM, "Small");
    gtk_scale_add_mark(GTK_SCALE(scale), high, GTK_POS_BOTTOM, "Large");
    gtk_widget_set_size_request(scale, 240, -1);
    g_settings_bind(dock, key, gtk_range_get_adjustment(GTK_RANGE(scale)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(scale), name);
    return scale;
}

void fg_dock_page(GtkWidget *body) {
    if (!dock) {
        GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.dock", TRUE) : NULL;
        if (schema) {
            dock = g_settings_new_full(schema, NULL, NULL);
            g_signal_connect(dock, "changed::pinned-apps", G_CALLBACK(pinned_changed), NULL);
            g_signal_connect(dock, "changed::groups", G_CALLBACK(pinned_changed), NULL);
        }
    }
    if (!dock) {
        fg_row(fg_group(body, "Dock"), "Dock preferences unavailable", "The org.stillo.dock schema is not installed.", NULL);
        return;
    }
    GtkWidget *card = fg_group(body, "Dock");
    g_autofree char *edge = g_settings_get_string(dock, "edge");
    GtkWidget *thumbs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
    gtk_style_context_add_class(gtk_widget_get_style_context(thumbs), "fg-thumbs");
    gtk_widget_set_halign(thumbs, GTK_ALIGN_CENTER);
    GtkWidget *first = edge_choice(NULL, "left", "Left", edge);
    gtk_box_pack_start(GTK_BOX(thumbs), first, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(thumbs), edge_choice(first, "bottom", "Bottom", edge), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(thumbs), edge_choice(first, "right", "Right", edge), FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(thumbs), "fg-title", g_strdup("Position on screen"), g_free);
    fg_card_add(card, thumbs);
    /* Three buttons side by side, so every choice, Smart hide included, is visible without opening a menu. */
    GtkWidget *hiding = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(hiding), "linked");
    g_autofree char *mode = g_settings_get_string(dock, "visibility");
    const char *const modes[][2] = {{"smart-hide", "Smart hide"}, {"auto-hide", "Auto-hide"}, {"always", "Always show"}};
    GtkWidget *group = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(modes); i++) {
        GtkWidget *button = gtk_radio_button_new_with_label_from_widget(group ? GTK_RADIO_BUTTON(group) : NULL, modes[i][1]);
        if (!group) group = button;
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
        g_object_set_data_full(G_OBJECT(button), "fg-mode", g_strdup(modes[i][0]), g_free);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), g_strcmp0(mode, modes[i][0]) == 0);
        g_signal_connect(button, "toggled", G_CALLBACK(visibility_toggled), dock);
        gtk_box_pack_start(GTK_BOX(hiding), button, FALSE, FALSE, 0);
    }
    g_signal_connect_object(dock, "changed::visibility", G_CALLBACK(visibility_changed), hiding, 0);
    fg_row(card, "Hide the dock", "Smart hide shows the dock until a window covers it. Auto-hide keeps it hidden until "
           "the pointer touches the screen edge. Hiding lets windows use the full height.", hiding);
    GtkWidget *delay = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 3000, 50);
    gtk_scale_set_draw_value(GTK_SCALE(delay), TRUE);
    gtk_scale_set_value_pos(GTK_SCALE(delay), GTK_POS_LEFT);
    g_signal_connect(delay, "format-value", G_CALLBACK(format_delay), NULL);
    gtk_widget_set_size_request(delay, 240, -1);
    g_settings_bind(dock, "hide-delay", gtk_range_get_adjustment(GTK_RANGE(delay)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(delay), "Hide delay");
    g_settings_bind_with_mapping(dock, "visibility", delay, "sensitive", G_SETTINGS_BIND_GET, hiding_mode, NULL, NULL, NULL);
    fg_row(card, "Hide delay", "How long the dock stays after the pointer leaves it or a window covers it.", delay);
    fg_row(card, "Size", "How large the dock's icons are.", size_slider("icon-size", 20, 64, 2, "Dock size"));
    GtkWidget *background = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 5);
    gtk_scale_set_draw_value(GTK_SCALE(background), FALSE);
    gtk_scale_add_mark(GTK_SCALE(background), 0, GTK_POS_BOTTOM, "None");
    gtk_scale_add_mark(GTK_SCALE(background), 100, GTK_POS_BOTTOM, "Solid");
    gtk_widget_set_size_request(background, 240, -1);
    g_settings_bind(dock, "background-opacity", gtk_range_get_adjustment(GTK_RANGE(background)), "value",
                    G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(background), "Dock background");
    fg_row(card, "Background", "How solid the bar behind the icons is. All the way left leaves only the icons.",
           background);
    GtkWidget *magnify = gtk_switch_new();
    g_settings_bind(dock, "magnify", magnify, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Magnification", "Icons grow as the pointer passes over them.", magnify);
    GtkWidget *bounce = gtk_switch_new();
    g_settings_bind(dock, "launch-bounce", bounce, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Bounce when opening", "An app's icon hops while the app starts.", bounce);
    GtkWidget *magnify_size = size_slider("magnify-size", 32, 128, 4, "Magnified size");
    g_settings_bind(dock, "magnify", magnify_size, "sensitive", G_SETTINGS_BIND_GET);
    fg_row(card, "Magnified size", NULL, magnify_size);
    GtkWidget *monitors = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(monitors), "all", "All displays");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(monitors), "primary", "Primary display only");
    g_settings_bind(dock, "monitors", monitors, "active-id", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Show on", NULL, monitors);
    GtkWidget *running = gtk_switch_new();
    g_settings_bind(dock, "show-running", running, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Show open apps", "Apps that are not pinned appear while they have a window.", running);
    GtkWidget *groups = gtk_switch_new();
    g_settings_bind(dock, "groups", groups, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "App groups", "Separate groups of pinned apps with a thin divider.", groups);
    GtkWidget *divide = gtk_switch_new();
    g_settings_bind(dock, "divide-running", divide, "active", G_SETTINGS_BIND_DEFAULT);
    g_settings_bind(dock, "show-running", divide, "sensitive", G_SETTINGS_BIND_GET);
    fg_row(card, "Divider before open apps", "A thin line sets apps that are open but not pinned apart.", divide);
    pinned_list(body);
    GtkWidget *bar = fg_group(body, "Top bar");
    GtkWidget *tray = gtk_spin_button_new_with_range(1, 32, 1);
    g_settings_bind(dock, "tray-visible-items", tray, "value", G_SETTINGS_BIND_DEFAULT);
    fg_row(bar, "Status icons", "More icons than this move into a menu at the end of the bar.", tray);
}
