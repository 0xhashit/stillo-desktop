#include "shell.h"
#include "filesearch.h"
#include "overview-motion.h"

#include <gdk/gdkx.h>
#include <gtk-layer-shell.h>

static GtkWidget *launcher, *search, *apps, *files, *file_group, *empty_message, *plugin_list, *plugin_group;
static GtkWidget *app_title, *result_count, *motion, *preview_list;
static GtkWidget *search_hint;
static GCancellable *file_cancel;
static GSettings *preferences;
static char *filter;
static guint app_matches;
static gboolean side_library;
static gboolean searching_files;
static int library_width, library_height_limit, library_columns;
/* Measured on open: one grid row with its spacing, and everything in the library that is not the grid.
 * Text scale and fonts change both, so fixed numbers cut the last visible row through its icons. */
static int row_pitch = 96, chrome_height = 146;
static gboolean split_library;
/* On Xorg the overview also covers every other monitor with that monitor's windows (motion overlays). */
static GPtrArray *companions;

static void style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static void cancel_files(void) {
    if (file_cancel) g_cancellable_cancel(file_cancel);
    g_clear_object(&file_cancel);
    searching_files = FALSE;
}

static void set_companions_open(gboolean open) {
    for (guint i = 0; companions && i < companions->len; ++i)
        fg_overview_motion_set_open(g_ptr_array_index(companions, i), open);
}

static void destroy_companions(void) {
    if (!companions) return;
    GPtrArray *all = companions;
    companions = NULL;
    for (guint i = 0; i < all->len; ++i) gtk_widget_destroy(gtk_widget_get_toplevel(g_ptr_array_index(all, i)));
    g_ptr_array_unref(all);
}

static void companion_gone(GtkWidget *window, gpointer motion) {
    (void)window;
    if (companions) g_ptr_array_remove(companions, motion);
}

static gboolean companion_click(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget; (void)data;
    if (event->button == GDK_BUTTON_PRIMARY) fg_launcher_close();
    return FALSE;
}

/* Another monitor's part of the Xorg overview: its blurred wallpaper, workspace strip and windows. */
static void open_companion(GdkMonitor *monitor, gboolean dark) {
    GtkWidget *previews = fg_x11_previews_new(monitor);
    if (!previews) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Stillo Overview");
    GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(window));
    if (visual) gtk_widget_set_visual(window, visual);
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(window), TRUE);
    /* Typing stays with the search field on the monitor where the overview was asked for. */
    gtk_window_set_accept_focus(GTK_WINDOW(window), FALSE);
    gtk_window_set_focus_on_map(GTK_WINDOW(window), FALSE);
    style(window, "fg-surface");
    if (!dark) style(window, "fg-light");
    GtkWidget *face = gtk_overlay_new();
    GtkWidget *backdrop = gtk_drawing_area_new();
    g_signal_connect(backdrop, "draw", G_CALLBACK(fg_draw_overview_wallpaper), NULL);
    gtk_container_add(GTK_CONTAINER(face), backdrop);
    GtkBorder room = fg_dock_overview_room(monitor);
    int dock = room.bottom;
    gtk_widget_set_margin_start(previews, 22 + room.left);
    gtk_widget_set_margin_end(previews, 22 + room.right);
    gtk_widget_set_margin_top(previews, 20);
    gtk_widget_set_margin_bottom(previews, MAX(20, dock + 8));
    gtk_overlay_add_overlay(GTK_OVERLAY(face), previews);
    int height = area.height - 36;
    fg_x11_previews_set_viewport(previews, area.width - 48 - room.left - room.right, height - 46 - dock);
    GtkWidget *motion_box = fg_overview_motion_new(window, face, FALSE);
    gtk_container_add(GTK_CONTAINER(window), motion_box);
    gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(window, "button-press-event", G_CALLBACK(companion_click), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(companion_gone), motion_box);
    gtk_window_set_default_size(GTK_WINDOW(window), area.width, height);
    gtk_window_move(GTK_WINDOW(window), area.x, area.y + 36);
    if (!companions) companions = g_ptr_array_new();
    g_ptr_array_add(companions, motion_box);
    gtk_widget_show_all(window);
    fg_overview_motion_set_open(motion_box, TRUE);
}

static void clear_launcher(GtkWidget *widget, gpointer data) {
    (void)widget; (void)data;
    destroy_companions();
    cancel_files();
    fg_plugin_search_cancel();
    launcher = NULL;
    search = apps = files = file_group = empty_message = app_title = plugin_list = plugin_group = NULL;
    search_hint = result_count = motion = preview_list = NULL;
    g_clear_pointer(&filter, g_free);
    side_library = FALSE;
}

void fg_launcher_close(void) {
    if (!launcher || !motion) return;
    if (side_library)
        gtk_layer_set_keyboard_mode(GTK_WINDOW(launcher), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    fg_overview_motion_set_open(motion, FALSE);
    set_companions_open(FALSE);
}

static void refresh_groups(void) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(files));
    int file_count = (int)g_list_length(rows);
    g_list_free(rows);
    rows = gtk_container_get_children(GTK_CONTAINER(plugin_list));
    int plugin_count = (int)g_list_length(rows);
    g_list_free(rows);
    gtk_widget_set_visible(plugin_group, plugin_count > 0);
    /* Plugin results count with files for headings, totals and the window height. */
    gboolean have_files = file_count > 0;
    gtk_widget_set_visible(file_group, have_files);
    file_count += plugin_count;
    have_files = file_count > 0;
    gtk_widget_set_visible(apps, app_matches > 0);
    gtk_widget_set_visible(app_title, app_matches > 0 && have_files);
    char *count = filter && *filter ? g_strdup_printf("%u %s", app_matches + file_count,
        app_matches + file_count == 1 ? "match" : "matches") : g_strdup_printf("%u installed", app_matches);
    gtk_label_set_text(GTK_LABEL(result_count), count);
    g_free(count);
    gtk_widget_set_visible(empty_message, !app_matches && !have_files);
    gtk_label_set_text(GTK_LABEL(empty_message), searching_files ? "Searching files…"
                       : fg_plugin_search_pending() ? "Searching…" : "No results");
    int height = library_height_limit;
    if (filter && *filter && !split_library) {
        int app_rows = (app_matches + library_columns - 1) / library_columns;
        int needed = chrome_height + (app_rows ? app_rows * row_pitch : 0)
                     + (file_count ? 25 + file_count * 39 : 0);
        height = CLAMP(needed, MIN(158, library_height_limit), library_height_limit);
    }
    if (GDK_IS_X11_DISPLAY(gtk_widget_get_display(launcher)))
        gtk_window_resize(GTK_WINDOW(launcher), library_width, height);
    else
        gtk_widget_set_size_request(launcher, library_width, height);
}

static void clear_rows(GtkWidget *container) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(container));
    for (GList *p = rows; p; p = p->next) gtk_widget_destroy(p->data);
    g_list_free(rows);
}

static void launch_file(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box; (void)data;
    const char *path = g_object_get_data(G_OBJECT(row), "file");
    GFile *file = g_file_new_for_path(path);
    char *uri = g_file_get_uri(file);
    GdkAppLaunchContext *context = gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(row)));
    gdk_app_launch_context_set_timestamp(context, gtk_get_current_event_time());
    GError *error = NULL;
    if (g_app_info_launch_default_for_uri(uri, G_APP_LAUNCH_CONTEXT(context), &error)) fg_launcher_close();
    else {
        GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(launcher), GTK_DIALOG_DESTROY_WITH_PARENT,
            GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "Could not open this file");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", error->message);
        g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
        gtk_widget_show(dialog);
        g_error_free(error);
    }
    g_object_unref(context);
    g_free(uri);
    g_object_unref(file);
}

static GtkWidget *heading(const char *text) {
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    style(label, "fg-section-title");
    return label;
}

static gint order_paths(gconstpointer a, gconstpointer b) {
    return g_strcmp0(*(const char *const *)a, *(const char *const *)b);
}

static void files_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    GTask *task = G_TASK(result);
    GPtrArray *paths = g_task_propagate_pointer(task, NULL);
    if (!paths) return;
    if (launcher && file_cancel == g_task_get_cancellable(task)) {
        searching_files = FALSE;
        g_ptr_array_sort(paths, order_paths);
        for (guint i = 0; i < paths->len; i++) {
            const char *path = g_ptr_array_index(paths, i);
            GtkWidget *row = gtk_list_box_row_new();
            g_object_set_data_full(G_OBJECT(row), "file", g_strdup(path), g_free);
            GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
            char *name = g_filename_display_basename(path);
            gboolean uncertain;
            char *type = g_content_type_guess(path, NULL, 0, &uncertain);
            GIcon *mime_icon = g_content_type_get_icon(type);
            GtkWidget *image = gtk_image_new_from_gicon(mime_icon, GTK_ICON_SIZE_BUTTON);
            gtk_image_set_pixel_size(GTK_IMAGE(image), 22);
            gtk_box_pack_start(GTK_BOX(line), image, FALSE, FALSE, 0);
            g_object_unref(mime_icon);
            g_free(type);
            GtkWidget *text = gtk_label_new(name);
            gtk_label_set_xalign(GTK_LABEL(text), 0);
            gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_MIDDLE);
            gtk_box_pack_start(GTK_BOX(line), text, TRUE, TRUE, 0);
            char *folder = g_path_get_dirname(path);
            char *display = g_filename_display_basename(folder);
            GtkWidget *parent = gtk_label_new(display);
            gtk_label_set_max_width_chars(GTK_LABEL(parent), 15);
            gtk_label_set_ellipsize(GTK_LABEL(parent), PANGO_ELLIPSIZE_END);
            style(parent, "fg-secondary");
            gtk_box_pack_end(GTK_BOX(line), parent, FALSE, FALSE, 0);
            gtk_container_add(GTK_CONTAINER(row), line);
            gtk_container_add(GTK_CONTAINER(files), row);
            char *tip = g_filename_display_name(path);
            gtk_widget_set_tooltip_text(row, tip);
            g_free(tip); g_free(display); g_free(folder); g_free(name);
        }
        gtk_widget_show_all(files);
        refresh_groups();
    }
    g_ptr_array_unref(paths);
}

static gboolean files_enabled(void) {
    return preferences && g_settings_get_boolean(preferences, "search-files");
}

static void start_files(GtkSearchEntry *entry, gpointer data) {
    (void)data;
    cancel_files();
    const char *text = gtk_entry_get_text(GTK_ENTRY(entry));
    clear_rows(plugin_list);
    fg_plugin_search_start(text, plugin_list, refresh_groups);
    if (*text && files_enabled()) {
        file_cancel = g_cancellable_new();
        searching_files = TRUE;
        fg_file_search(text, g_settings_get_strv(preferences, "search-folders"), file_cancel, files_ready);
    }
    refresh_groups();
}

static gboolean app_matches_query(GtkFlowBoxChild *child, gpointer data) {
    (void)data;
    const char *name = g_object_get_data(G_OBJECT(child), "search-text");
    return !filter || !*filter || (name && strstr(name, filter));
}

static void query_changed(GtkEntry *entry, gpointer data) {
    (void)data;
    cancel_files();
    clear_rows(files);
    g_free(filter);
    filter = g_utf8_casefold(gtk_entry_get_text(entry), -1);
    gtk_widget_set_visible(search_hint, !*filter);
    gtk_flow_box_invalidate_filter(GTK_FLOW_BOX(apps));
    app_matches = 0;
    for (gint i = 0;; i++) {
        GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(apps), i);
        if (!child) break;
        if (gtk_widget_get_child_visible(GTK_WIDGET(child))) app_matches++;
    }
    searching_files = *filter && files_enabled();
    refresh_groups();
}

static void settings_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    if (!launcher) return;
    const char *hint = files_enabled() ? "Search applications and files" : "Search applications";
    gtk_label_set_text(GTK_LABEL(search_hint), hint);
    atk_object_set_name(gtk_widget_get_accessible(search), hint);
    query_changed(GTK_ENTRY(search), NULL);
    start_files(GTK_SEARCH_ENTRY(search), NULL);
}

static void launch_app(GtkFlowBox *box, GtkFlowBoxChild *child, gpointer data) {
    (void)box; (void)data;
    if (fg_shell_launch(g_object_get_data(G_OBJECT(child), "app"), GTK_WIDGET(child))) fg_launcher_close();
}

static GtkWidget *first_result(void) {
    for (int i = 0;; i++) {
        GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(apps), i);
        if (!child) break;
        if (gtk_widget_get_child_visible(GTK_WIDGET(child))) return GTK_WIDGET(child);
    }
    GtkListBoxRow *file = gtk_list_box_get_row_at_index(GTK_LIST_BOX(files), 0);
    return GTK_WIDGET(file ? file : gtk_list_box_get_row_at_index(GTK_LIST_BOX(plugin_list), 0));
}

static void launch_plugin_result(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box; (void)data;
    if (fg_plugin_search_activate(row)) fg_launcher_close();
}

static void activate_search(GtkEntry *entry, gpointer data) {
    (void)entry; (void)data;
    if ((!filter || !*filter) && preview_list) {
        GtkWidget *window = fg_x11_previews_first(preview_list);
        if (window) { gtk_button_clicked(GTK_BUTTON(window)); return; }
    }
    GtkWidget *first = first_result();
    if (GTK_IS_FLOW_BOX_CHILD(first)) launch_app(GTK_FLOW_BOX(apps), GTK_FLOW_BOX_CHILD(first), NULL);
    else if (GTK_IS_LIST_BOX_ROW(first) && gtk_widget_get_parent(first) == plugin_list)
        launch_plugin_result(GTK_LIST_BOX(plugin_list), GTK_LIST_BOX_ROW(first), NULL);
    else if (GTK_IS_LIST_BOX_ROW(first)) launch_file(GTK_LIST_BOX(files), GTK_LIST_BOX_ROW(first), NULL);
}

static gboolean key_press(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget; (void)data;
    if (event->keyval == GDK_KEY_Escape) {
        fg_launcher_close();
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Down && gtk_widget_has_focus(search)) {
        GtkWidget *first = (!filter || !*filter) && preview_list ? fg_x11_previews_first(preview_list) : NULL;
        if (!first) first = first_result();
        if (first) gtk_widget_grab_focus(first);
        return first != NULL;
    }
    /* F6 moves between the search field and the open windows, as in the Wayland overview. */
    if (event->keyval == GDK_KEY_F6) {
        GtkWidget *window = preview_list ? fg_x11_previews_first(preview_list) : NULL;
        if (gtk_widget_has_focus(search) && window) gtk_widget_grab_focus(window);
        else gtk_widget_grab_focus(search);
        return TRUE;
    }
    if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_f) {
        gtk_widget_grab_focus(search);
        return TRUE;
    }
    return FALSE;
}

struct SuiteApp { const char *id, *alternative, *alias, *german; };
static const struct SuiteApp suite[] = {
    {"thunar.desktop", "org.gnome.Nautilus.desktop", "Files", "Dateien"},
    {"org.gnome.Epiphany.desktop", NULL, "Web", "Internet"},
    {"org.xfce.orage.desktop", "org.gnome.Calendar.desktop", "Calendar", "Kalender"},
    {"org.xfce.mousepad.desktop", "org.gnome.TextEditor.desktop", "Text Editor", "Texteditor"},
    {"org.stillo.Terminal.desktop", NULL, "Terminal", "Terminal"},
    {"org.stillo.Settings.desktop", NULL, "Settings", "Einstellungen"},
    {"galculator.desktop", "org.gnome.Calculator.desktop", "Calculator", "Taschenrechner"},
    {"org.xfce.ristretto.desktop", NULL, "Images", "Bilder"},
    {"atril.desktop", "org.gnome.Papers.desktop", "Documents", "Dokumente"},
    {"org.xfce.Parole.desktop", NULL, "Media Player", "Medienspieler"},
    {"xarchiver.desktop", NULL, "Archive Manager", "Archivverwaltung"},
    {"xfce4-taskmanager.desktop", "org.xfce.TaskManager.desktop", "System Monitor", "Systemmonitor"},
    {"org.stillo.Screenshot.desktop", NULL, "Screenshot", "Bildschirmfoto"}
};

static guint suite_index(GAppInfo *app) {
    const char *id = g_app_info_get_id(app);
    for (guint i = 0; id && i < G_N_ELEMENTS(suite); i++)
        if (!g_ascii_strcasecmp(id, suite[i].id) ||
            (suite[i].alternative && !g_ascii_strcasecmp(id, suite[i].alternative))) return i;
    return G_N_ELEMENTS(suite);
}

static const char *app_alias(GAppInfo *app) {
    guint i = suite_index(app);
    if (i == G_N_ELEMENTS(suite)) return g_app_info_get_display_name(app);
    const char *lang = g_get_language_names()[0];
    if (g_str_has_prefix(lang, "de")) return suite[i].german;
    if (*lang == 'C' || g_str_has_prefix(lang, "en")) return suite[i].alias;
    /* Other locales use the translated name provided by the application. */
    const char *generic = G_IS_DESKTOP_APP_INFO(app) ? g_desktop_app_info_get_generic_name(G_DESKTOP_APP_INFO(app)) : NULL;
    return generic && *generic ? generic : g_app_info_get_display_name(app);
}

static gint order_apps(gconstpointer a, gconstpointer b) {
    guint ia = suite_index((GAppInfo *)a), ib = suite_index((GAppInfo *)b);
    if (ia != ib) return ia < ib ? -1 : 1;
    return g_utf8_collate(app_alias((GAppInfo *)a), app_alias((GAppInfo *)b));
}

static void list_apps(void) {
    GList *installed = g_list_sort(g_app_info_get_all(), order_apps);
    for (GList *p = installed; p; p = p->next) {
        GAppInfo *app = p->data;
        if (!g_app_info_should_show(app)) continue;
        GtkWidget *child = gtk_flow_box_child_new();
        style(child, "fg-app-tile");
        if (suite_index(app) < 6) style(child, "fg-daily-app");
        GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
        GIcon *icon = g_app_info_get_icon(app);
        GtkWidget *image = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_LARGE_TOOLBAR)
                                : gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_LARGE_TOOLBAR);
        gtk_image_set_pixel_size(GTK_IMAGE(image), 48);
        gtk_box_pack_start(GTK_BOX(tile), image, FALSE, FALSE, 0);
        const char *name = g_app_info_get_display_name(app), *alias = app_alias(app);
        GtkWidget *label = gtk_label_new(alias);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_lines(GTK_LABEL(label), 2);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 16);
        gtk_widget_set_valign(label, GTK_ALIGN_START);
        gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
        gtk_box_pack_start(GTK_BOX(tile), label, FALSE, FALSE, 0);
        gtk_widget_set_tooltip_text(child, name);
        atk_object_set_name(gtk_widget_get_accessible(child), alias);
        atk_object_set_description(gtk_widget_get_accessible(child), name);
        gtk_container_add(GTK_CONTAINER(child), tile);
        g_object_set_data_full(G_OBJECT(child), "app", g_object_ref(app), g_object_unref);
        const char *id = g_app_info_get_id(app);
        const char *executable = g_app_info_get_executable(app);
        char *terms = g_strjoin(" ", alias, name, g_app_info_get_name(app), id ? id : "", executable ? executable : "", NULL);
        g_object_set_data_full(G_OBJECT(child), "search-text", g_utf8_casefold(terms, -1), g_free);
        g_free(terms);
        gtk_flow_box_insert(GTK_FLOW_BOX(apps), child, -1);
    }
    g_list_free_full(installed, g_object_unref);
}

static void measure_library(GtkWidget *content, GtkWidget *scroll, gboolean split, int column_width) {
    /* The flow box is homogeneous, so every row is as tall as its tallest tile (two-line names). Measure at
     * the column width the grid will give each tile: a name that fits on one line unconstrained may wrap. */
    gtk_widget_show_all(apps);
    int tallest = 0;
    GList *children = gtk_container_get_children(GTK_CONTAINER(apps));
    for (GList *p = children; p; p = p->next) {
        int natural = 0, at_width = 0;
        gtk_widget_get_preferred_height(p->data, NULL, &natural);
        if (column_width > 0) gtk_widget_get_preferred_height_for_width(p->data, column_width, NULL, &at_width);
        tallest = MAX(tallest, MAX(natural, at_width));
    }
    g_list_free(children);
    if (tallest > 0) row_pitch = tallest + gtk_flow_box_get_row_spacing(GTK_FLOW_BOX(apps));
    /* With the results hidden, the rest of the library is the title, search, previews and padding.
     * show_all and the first query put the results back as they should be. */
    gtk_widget_show_all(content);
    GtkWidget *results[] = {apps, app_title, file_group, plugin_group, empty_message};
    for (gsize i = 0; i < G_N_ELEMENTS(results); i++) gtk_widget_hide(results[i]);
    int natural = 0;
    gtk_widget_get_preferred_height(content, NULL, &natural);
    int bar = 0;
    GtkWidget *scrollbar = gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(scroll));
    if (scrollbar) gtk_widget_get_preferred_height(scrollbar, &bar, NULL);
    /* The empty scroller still asks for its scrollbar's minimum; the last row needs no spacing below. */
    chrome_height = natural - bar - gtk_flow_box_get_row_spacing(GTK_FLOW_BOX(apps)) + (split ? 40 : 0);
}

static void show_library(GdkMonitor *monitor, gboolean side) {
    if (!monitor) return;
    GdkDisplay *display = gdk_monitor_get_display(monitor);
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    preview_list = side ? NULL : fg_x11_previews_new(monitor);
    split_library = preview_list && area.width >= 880;
    int side_width = CLAMP(area.width * 42 / 100, 220, 540);
    int width = side ? side_width : split_library ? MIN(1300, area.width - 40) : MIN(850, area.width - 42);
    width = MAX(190, width);
    int drawer_width = split_library ? MIN(side_width, width / 2) : width;
    int columns = CLAMP((drawer_width - 36) / 113, 2, 7);
    launcher = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    side_library = side;
    gtk_window_set_title(GTK_WINDOW(launcher), "Stillo Applications");
    GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(launcher));
    if (visual) gtk_widget_set_visual(launcher, visual);
    gtk_window_set_decorated(GTK_WINDOW(launcher), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(launcher), TRUE);
    style(launcher, "fg-surface");
    gboolean dark;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &dark, NULL);
    if (!dark) style(launcher, "fg-light");
    if (!GDK_IS_X11_DISPLAY(display)) {
        gtk_layer_init_for_window(GTK_WINDOW(launcher));
        gtk_layer_set_namespace(GTK_WINDOW(launcher), side ? "stillo-overview-search" : "stillo-launcher");
        gtk_layer_set_monitor(GTK_WINDOW(launcher), monitor);
        gtk_layer_set_layer(GTK_WINDOW(launcher), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(launcher), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        if (side) {
            gtk_layer_set_anchor(GTK_WINDOW(launcher), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
            gtk_layer_set_margin(GTK_WINDOW(launcher), GTK_LAYER_SHELL_EDGE_RIGHT, 20);
        }
    }
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    style(content, "fg-launcher");
    GtkWidget *face = content;
    if (split_library) {
        face = gtk_overlay_new();
        GtkWidget *backdrop = gtk_drawing_area_new();
        g_signal_connect(backdrop, "draw", G_CALLBACK(fg_draw_overview_wallpaper), NULL);
        gtk_container_add(GTK_CONTAINER(face), backdrop);
        GtkWidget *panes = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 22);
        gtk_widget_set_margin_start(panes, 22);
        gtk_widget_set_margin_top(panes, 20);
        gtk_widget_set_margin_bottom(panes, 20);
        gtk_widget_set_margin_end(panes, 20);
        gtk_overlay_add_overlay(GTK_OVERLAY(face), panes);
        GtkWidget *windows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_box_pack_start(GTK_BOX(windows), preview_list, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(panes), windows, TRUE, TRUE, 0);
        gtk_widget_set_size_request(content, drawer_width, -1);
        gtk_box_pack_end(GTK_BOX(panes), content, FALSE, TRUE, 0);
    }
    motion = fg_overview_motion_new(launcher, face, side);
    gtk_container_add(GTK_CONTAINER(launcher), motion);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(content), top, FALSE, FALSE, 0);
    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    GtkWidget *title = heading("Applications");
    style(title, "fg-library-title");
    gtk_box_pack_start(GTK_BOX(titles), title, FALSE, FALSE, 0);
    result_count = gtk_label_new(NULL);
    style(result_count, "fg-secondary");
    gtk_label_set_xalign(GTK_LABEL(result_count), 0);
    gtk_box_pack_start(GTK_BOX(titles), result_count, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(top), titles, TRUE, TRUE, 0);
    search = gtk_search_entry_new();
    const char *hint = files_enabled() ? "Search applications and files" : "Search applications";
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), NULL);
    atk_object_set_name(gtk_widget_get_accessible(search), hint);
    GtkWidget *search_box = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(search_box), search);
    search_hint = gtk_label_new(hint);
    style(search_hint, "fg-search-hint");
    gtk_widget_set_halign(search_hint, GTK_ALIGN_START);
    gtk_widget_set_margin_start(search_hint, 34);
    gtk_overlay_add_overlay(GTK_OVERLAY(search_box), search_hint);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(search_box), search_hint, TRUE);
    gtk_box_pack_start(GTK_BOX(content), search_box, FALSE, FALSE, 0);
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    style(close, "fg-library-close");
    gtk_widget_set_valign(close, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(close, "Close overview (Esc)");
    atk_object_set_name(gtk_widget_get_accessible(close), "Close overview");
    g_signal_connect_swapped(close, "clicked", G_CALLBACK(fg_launcher_close), NULL);
    gtk_box_pack_end(GTK_BOX(top), close, FALSE, FALSE, 0);

    if (preview_list && !split_library) {
        gtk_widget_set_size_request(preview_list, -1, 150);
        gtk_box_pack_start(GTK_BOX(content), preview_list, FALSE, FALSE, 0);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(content), scroll, TRUE, TRUE, 0);
    GtkWidget *sections = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_add(GTK_CONTAINER(scroll), sections);
    app_title = heading("Applications");
    gtk_box_pack_start(GTK_BOX(sections), app_title, FALSE, FALSE, 0);
    apps = gtk_flow_box_new();
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(apps), TRUE);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(apps), 4);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(apps), 3);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(apps), columns);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(apps), columns);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(apps), GTK_SELECTION_SINGLE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(apps), TRUE);
    gtk_box_pack_start(GTK_BOX(sections), apps, FALSE, FALSE, 0);
    list_apps();
    gtk_flow_box_set_filter_func(GTK_FLOW_BOX(apps), app_matches_query, NULL, NULL);
    file_group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_box_pack_start(GTK_BOX(sections), file_group, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(file_group), heading("Files"), FALSE, FALSE, 0);
    files = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(files), TRUE);
    gtk_box_pack_start(GTK_BOX(file_group), files, FALSE, FALSE, 0);
    plugin_group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_box_pack_start(GTK_BOX(sections), plugin_group, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(plugin_group), heading("From plugins"), FALSE, FALSE, 0);
    plugin_list = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(plugin_list), TRUE);
    gtk_box_pack_start(GTK_BOX(plugin_group), plugin_list, FALSE, FALSE, 0);
    g_signal_connect(plugin_list, "row-activated", G_CALLBACK(launch_plugin_result), NULL);
    empty_message = gtk_label_new(NULL);
    style(empty_message, "fg-secondary");
    gtk_box_pack_start(GTK_BOX(sections), empty_message, FALSE, FALSE, 12);
    g_signal_connect(search, "changed", G_CALLBACK(query_changed), NULL);
    g_signal_connect(search, "search-changed", G_CALLBACK(start_files), NULL);
    g_signal_connect(search, "activate", G_CALLBACK(activate_search), NULL);
    g_signal_connect(apps, "child-activated", G_CALLBACK(launch_app), NULL);
    g_signal_connect(files, "row-activated", G_CALLBACK(launch_file), NULL);
    g_signal_connect(launcher, "destroy", G_CALLBACK(clear_launcher), NULL);
    g_signal_connect(launcher, "key-press-event", G_CALLBACK(key_press), NULL);
    GList *children = gtk_container_get_children(GTK_CONTAINER(apps));
    int rows = MAX(1, (int)(g_list_length(children) + columns - 1) / columns);
    g_list_free(children);
    /* The launcher's padding and border (main.c) and the grid's column spacing leave this much per tile. */
    int column_width = (drawer_width - 46 - (columns - 1) * gtk_flow_box_get_column_spacing(GTK_FLOW_BOX(apps))) / columns;
    measure_library(content, scroll, split_library, column_width);
    /* Show whole rows only: the grid's visible height is a multiple of the row pitch. */
    int limit = MAX(180, area.height - 72);
    GtkBorder room = fg_dock_overview_room(monitor);
    if (split_library) limit = MAX(180, area.height - 36 - room.bottom - 48);
    if (!GDK_IS_X11_DISPLAY(display)) limit = MIN(limit, MAX(180, area.height - 36 - room.bottom - 24));
    int shown = MIN(rows, 6);
    while (shown > 1 && chrome_height + shown * row_pitch > limit) shown--;
    int height = chrome_height + shown * row_pitch;
    if (split_library) {
        /* Mission Control on Xorg: the overview fills the display under the top bar, previews on the left
         * and the library drawer on the right, sized to whole rows and kept clear of the dock. */
        GtkWidget *panes = gtk_widget_get_parent(content);
        gtk_widget_set_margin_bottom(panes, MAX(20, room.bottom + 8));
        gtk_widget_set_margin_start(panes, 22 + room.left);
        gtk_widget_set_margin_end(panes, 20 + room.right);
        gtk_widget_set_size_request(content, drawer_width, height - 40);
        gtk_widget_set_valign(content, GTK_ALIGN_CENTER);
        width = area.width;
        height = area.height - 36;
    }
    if (preview_list) fg_x11_previews_set_viewport(preview_list,
        split_library ? width - drawer_width - 66 - room.left - room.right : width - 48,
        split_library ? height - 46 - room.bottom : 150);
    library_width = width;
    library_height_limit = height;
    library_columns = columns;
    gtk_window_set_default_size(GTK_WINDOW(launcher), width, height);
    if (GDK_IS_X11_DISPLAY(display) && split_library)
        gtk_window_move(GTK_WINDOW(launcher), area.x, area.y + 36);
    else if (GDK_IS_X11_DISPLAY(display))
        gtk_window_move(GTK_WINDOW(launcher), area.x + (area.width - width) / 2, area.y + (area.height - height) / 2);
    else {
        /* Layer-shell derives its protocol size from the widget requisition.
         * A scrolled window's minimum alone leaves only a sliver of the app grid. */
        gtk_widget_set_size_request(launcher, width, height);
        gtk_layer_set_anchor(GTK_WINDOW(launcher), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        /* The compositor places this surface inside the area the bar and dock leave free. */
        int usable = area.height - 36 - room.bottom;
        gtk_layer_set_margin(GTK_WINDOW(launcher), GTK_LAYER_SHELL_EDGE_TOP, MAX(0, (usable - height) / 2));
    }
    gtk_widget_show_all(launcher);
    query_changed(GTK_ENTRY(search), NULL);
    gtk_widget_grab_focus(search);
    fg_overview_motion_set_open(motion, TRUE);
    if (split_library) {
        for (int i = 0; i < gdk_display_get_n_monitors(display); ++i) {
            GdkMonitor *other = gdk_display_get_monitor(display, i);
            if (other != monitor) open_companion(other, dark);
        }
    }
    if (GDK_IS_X11_DISPLAY(display)) gtk_window_present_with_time(GTK_WINDOW(launcher), gtk_get_current_event_time());
}

void fg_launcher_toggle(GdkMonitor *monitor) {
    if (!launcher) show_library(monitor, FALSE);
    else if (side_library && !fg_overview_motion_is_closing(motion)) {
        /* The app-grid button replaces the overview's search column with one full library.
         * Unmapping the search surface also closes the compositor overview. */
        gtk_widget_destroy(launcher);
        show_library(monitor, FALSE);
    }
    else if (fg_overview_motion_is_closing(motion)) {
        if (side_library) gtk_layer_set_keyboard_mode(GTK_WINDOW(launcher), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        fg_overview_motion_set_open(motion, TRUE);
        set_companions_open(TRUE);
        gtk_widget_grab_focus(search);
        if (GDK_IS_X11_DISPLAY(gtk_widget_get_display(launcher)))
            gtk_window_present_with_time(GTK_WINDOW(launcher), gtk_get_current_event_time());
    } else fg_launcher_close();
}

static void on_command(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                       const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    GdkDisplay *display = gdk_display_get_default();
    if (g_str_equal(signal, "HideOverviewSearch")) {
        if (side_library) fg_launcher_close();
        return;
    }
    GdkMonitor *monitor = NULL;
    if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ii)"))) {
        int x, y;
        g_variant_get(parameters, "(ii)", &x, &y);
        monitor = gdk_display_get_monitor_at_point(display, x, y);
    }
    if (!monitor) {
        /* Super pressed on Xorg: the overview's search goes to the monitor under the pointer. */
        GdkSeat *seat = gdk_display_get_default_seat(display);
        GdkDevice *pointer = seat ? gdk_seat_get_pointer(seat) : NULL;
        if (pointer) {
            int x, y;
            gdk_device_get_position(pointer, NULL, &x, &y);
            monitor = gdk_display_get_monitor_at_point(display, x, y);
        }
    }
    if (!monitor) monitor = gdk_display_get_primary_monitor(display);
    if (!monitor && gdk_display_get_n_monitors(display)) monitor = gdk_display_get_monitor(display, 0);
    if (g_str_equal(signal, "ShowOverviewSearch")) {
        if (!side_library) {
            if (launcher) gtk_widget_destroy(launcher);
            show_library(monitor, TRUE);
        } else if (fg_overview_motion_is_closing(motion)) {
            gtk_layer_set_keyboard_mode(GTK_WINDOW(launcher), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
            fg_overview_motion_set_open(motion, TRUE);
            gtk_widget_grab_focus(search);
        }
    } else if (g_str_equal(signal, "ToggleOverview")) fg_launcher_toggle(monitor);
}

void fg_launcher_init(GDBusConnection *bus) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    if (schema) {
        if (g_settings_schema_has_key(schema, "search-files") && g_settings_schema_has_key(schema, "search-folders")) {
            preferences = g_settings_new_full(schema, NULL, NULL);
            g_signal_connect(preferences, "changed::search-files", G_CALLBACK(settings_changed), NULL);
            g_signal_connect(preferences, "changed::search-folders", G_CALLBACK(settings_changed), NULL);
        }
        g_settings_schema_unref(schema);
    }
    if (bus) g_dbus_connection_signal_subscribe(bus, NULL, "org.stillo.Shell", NULL,
        "/org/stillo/Shell", NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_command, NULL, NULL);
}
