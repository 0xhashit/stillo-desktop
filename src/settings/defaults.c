// Default Apps: the app that opens each kind of link and file, written to the user's mimeapps.list (through
// GIO, which every toolkit and xdg-open read), and the preferred terminal, written to xdg-terminals.list as
// the xdg-terminal-exec convention describes (Stillo's Super+Return reads it too).
#include "settings.h"
#include <gio/gdesktopappinfo.h>
#include <string.h>

typedef struct {
    const char *title, *detail;
    const char *const *types; /* the first one decides which apps are offered and which one is current */
    const char *icon, *tint;
} Category;

static const char *const web[] = {"x-scheme-handler/https", "x-scheme-handler/http", "text/html",
                                  "application/xhtml+xml", NULL};
static const char *const mail[] = {"x-scheme-handler/mailto", "message/rfc822", NULL};
static const char *const files[] = {"inode/directory", NULL};
static const char *const text[] = {"text/plain", "text/markdown", "text/x-csrc", "text/x-chdr", "text/x-python",
                                   "application/x-shellscript", "application/json", "application/xml", NULL};
static const char *const images[] = {"image/png", "image/jpeg", "image/gif", "image/webp", "image/bmp",
                                     "image/tiff", "image/svg+xml", "image/avif", "image/heic", NULL};
static const char *const video[] = {"video/mp4", "video/x-matroska", "video/webm", "video/quicktime",
                                    "video/x-msvideo", "video/mpeg", "video/ogg", NULL};
static const char *const music[] = {"audio/mpeg", "audio/flac", "audio/ogg", "audio/x-vorbis+ogg", "audio/opus",
                                    "audio/x-wav", "audio/mp4", "audio/aac", "audio/x-m4a", NULL};
static const char *const pdf[] = {"application/pdf", NULL};

static const Category categories[] = {
    {"Web browser", "Links and web pages", web, "web-browser-symbolic", "blue"},
    {"Mail", "Email links", mail, "mail-unread-symbolic", "blue"},
    {"Files", "Folders", files, "folder-symbolic", "teal"},
    {"Text editor", "Plain text, notes and source code", text, "accessories-text-editor-symbolic", "orange"},
    {"Images", "Photos and pictures", images, "image-x-generic-symbolic", "purple"},
    {"Video", "Movies and video clips", video, "video-x-generic-symbolic", "pink"},
    {"Music", "Songs and other audio", music, "audio-x-generic-symbolic", "red"},
    {"PDF documents", "Documents to read and print", pdf, "x-office-document-symbolic", "red"},
};

/* The wheel scrolls the page, rather than silently picking another app in a list it passes over. */
static gboolean pass_scroll(GtkWidget *widget, GdkEvent *event, gpointer data) {
    (void)data;
    GtkWidget *page = gtk_widget_get_ancestor(widget, GTK_TYPE_SCROLLED_WINDOW);
    if (page)
        gtk_propagate_event(page, event);
    return TRUE;
}

static gboolean handles(GAppInfo *app, const char *type) {
    GList *apps = g_app_info_get_all_for_type(type);
    gboolean found = FALSE;
    for (GList *p = apps; p && !found; p = p->next)
        found = g_app_info_equal(app, p->data);
    g_list_free_full(apps, g_object_unref);
    return found;
}

static void choose_category(GtkAppChooserButton *button, gpointer data) {
    const Category *c = data;
    GAppInfo *app = gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(button));
    if (!app)
        return;
    GAppInfo *current = g_app_info_get_default_for_type(c->types[0], FALSE);
    gboolean same = current && g_app_info_equal(app, current);
    g_clear_object(&current);
    if (same) { /* the button showing the current choice, not a new one */
        g_object_unref(app);
        return;
    }
    GError *error = NULL;
    /* Every type in the group that the app can open follows; types it cannot open keep their app. */
    for (int i = 0; c->types[i] && !error; i++)
        if (i == 0 || handles(app, c->types[i]))
            g_app_info_set_as_default_for_type(app, c->types[i], &error);
    if (error) {
        fg_error(error->message);
        g_error_free(error);
    }
    /* Stillo Files answers "show this folder" requests (FileManager1) only while it is the folder default:
     * let it take that over, or hand it back, now. */
    g_autofree char *files_bin = g_str_equal(c->types[0], "inode/directory") ? g_find_program_in_path("stillo-files") : NULL;
    if (files_bin) {
        const char *argv[] = {files_bin, "--sync-default", NULL};
        g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                      NULL, NULL);
    }
    g_object_unref(app);
}

/* ---- Terminal ---- */

static char *terminals_path(void) {
    return g_build_filename(g_get_user_config_dir(), "xdg-terminals.list", NULL);
}

static char *preferred_terminal(void) {
    g_autofree char *path = terminals_path(), *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return NULL;
    for (char *line = strtok(contents, "\n"); line; line = strtok(NULL, "\n")) {
        g_strstrip(line);
        if (*line && *line != '#' && *line != '-')
            return g_strdup(line[0] == '+' ? line + 1 : line);
    }
    return NULL;
}

static void choose_terminal(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id)
        return;
    g_autofree char *path = terminals_path(), *old = NULL;
    GString *list = g_string_new(id);
    g_string_append_c(list, '\n');
    if (g_file_get_contents(path, &old, NULL, NULL)) { /* keep the rest of the user's order below */
        g_auto(GStrv) lines = g_strsplit(old, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            const char *entry = g_strstrip(lines[i]);
            if (*entry && strcmp(entry[0] == '+' ? entry + 1 : entry, id) != 0)
                g_string_append_printf(list, "%s\n", entry);
        }
    }
    g_autofree char *folder = g_path_get_dirname(path);
    GError *error = NULL;
    if (g_mkdir_with_parents(folder, 0700) != 0 || !g_file_set_contents(path, list->str, -1, &error)) {
        fg_error(error ? error->message : "Could not save the terminal choice.");
        g_clear_error(&error);
    }
    g_string_free(list, TRUE);
}

static GtkWidget *terminal_choice(void) {
    GtkListStore *store = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_ICON, G_TYPE_STRING);
    GList *apps = g_app_info_get_all();
    g_autofree char *current = preferred_terminal();
    const char *fallback = NULL;
    for (GList *p = apps; p; p = p->next) {
        if (!G_IS_DESKTOP_APP_INFO(p->data))
            continue;
        GDesktopAppInfo *app = p->data;
        const char *categories = g_desktop_app_info_get_categories(app);
        if (!categories || !strstr(categories, "TerminalEmulator") || g_desktop_app_info_get_nodisplay(app))
            continue;
        const char *id = g_app_info_get_id(G_APP_INFO(app));
        gtk_list_store_insert_with_values(store, NULL, -1, 0, id, 1, g_app_info_get_icon(G_APP_INFO(app)), 2,
                                          g_app_info_get_display_name(G_APP_INFO(app)), -1);
        if (g_str_equal(id, "org.stillo.Terminal.desktop"))
            fallback = "org.stillo.Terminal.desktop";
    }
    GtkWidget *box = gtk_combo_box_new_with_model(GTK_TREE_MODEL(store));
    g_object_unref(store);
    gtk_combo_box_set_id_column(GTK_COMBO_BOX(box), 0);
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new(), *name = gtk_cell_renderer_text_new();
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(box), icon, FALSE);
    gtk_cell_layout_add_attribute(GTK_CELL_LAYOUT(box), icon, "gicon", 1);
    gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(box), name, TRUE);
    gtk_cell_layout_add_attribute(GTK_CELL_LAYOUT(box), name, "text", 2);
    if (!(current && gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), current)) &&
        !(fallback && gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), fallback)))
        gtk_combo_box_set_active(GTK_COMBO_BOX(box), 0); /* shown only; nothing is saved until a choice */
    g_signal_connect(box, "changed", G_CALLBACK(choose_terminal), NULL);
    g_list_free_full(apps, g_object_unref);
    return box;
}

/* ---- Every file type ---- */

typedef struct {
    GtkWidget *list, *entry, *more, *heading;
    GPtrArray *types; /* every content type some installed app opens */
} TypeList;

static void type_list_free(gpointer data) {
    TypeList *t = data;
    g_ptr_array_unref(t->types);
    g_free(t);
}

static int by_description(gconstpointer a, gconstpointer b) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    g_autofree char *dx = g_content_type_get_description(x), *dy = g_content_type_get_description(y);
    int order = g_utf8_collate(dx, dy);
    return order ? order : strcmp(x, y);
}

static GPtrArray *known_types(void) {
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *apps = g_app_info_get_all();
    for (GList *p = apps; p; p = p->next) {
        const char **types = g_app_info_get_supported_types(p->data);
        for (int i = 0; types && types[i]; i++)
            if (strchr(types[i], '/'))
                g_hash_table_add(seen, g_strdup(types[i]));
    }
    g_list_free_full(apps, g_object_unref);
    GPtrArray *types = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, seen);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        g_ptr_array_add(types, key);
        g_hash_table_iter_steal(&iter);
    }
    g_hash_table_unref(seen);
    g_ptr_array_sort(types, by_description);
    return types;
}

static void fill_types(TypeList *t);

/* The file types whose app the user chose: GIO writes them to the user's own mimeapps.list. */
static GHashTable *changed_types(void) {
    GHashTable *set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "mimeapps.list", NULL);
    g_autoptr(GKeyFile) file = g_key_file_new();
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL)) {
        g_auto(GStrv) keys = g_key_file_get_keys(file, "Default Applications", NULL, NULL);
        for (int i = 0; keys && keys[i]; i++)
            g_hash_table_add(set, g_strdup(keys[i]));
    }
    return set;
}

/* GIO describes a type it has no name for as "application/x-foo type"; the bare type then reads better. */
static char *type_title(const char *type) {
    g_autofree char *description = g_content_type_get_description(type);
    g_autofree char *generic = g_strdup_printf("%s type", type);
    return g_str_equal(description, generic) ? g_strdup(type) : g_steal_pointer(&description);
}

static void picked(GtkDialog *dialog, int response, gpointer data) {
    TypeList *t = data;
    if (response == GTK_RESPONSE_OK) {
        GAppInfo *app = gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(dialog));
        const char *type = gtk_app_chooser_get_content_type(GTK_APP_CHOOSER(dialog));
        GError *error = NULL;
        if (app && !g_app_info_set_as_default_for_type(app, type, &error)) {
            fg_error(error->message);
            g_error_free(error);
        }
        g_clear_object(&app);
        if (fg_settings_window && gtk_widget_get_parent(t->list))
            fill_types(t);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void change_type(GtkButton *button, gpointer data) {
    const char *type = g_object_get_data(G_OBJECT(button), "type");
    GtkWidget *dialog = gtk_app_chooser_dialog_new_for_content_type(fg_settings_window, GTK_DIALOG_MODAL, type);
    g_autofree char *description = g_content_type_get_description(type);
    g_autofree char *heading = g_strdup_printf("Open %s with", description);
    gtk_app_chooser_dialog_set_heading(GTK_APP_CHOOSER_DIALOG(dialog), heading);
    g_signal_connect(dialog, "response", G_CALLBACK(picked), data);
    gtk_widget_show(dialog);
}

static void reset_type(GtkButton *button, gpointer data) {
    g_app_info_reset_type_associations(g_object_get_data(G_OBJECT(button), "type"));
    fill_types(data);
}

static void type_row(TypeList *t, const char *type, gboolean changed) {
    g_autofree char *title = type_title(type);
    g_autofree char *description = g_content_type_get_description(type);
    GtkWidget *tile = fg_tile("text-x-generic-symbolic", NULL);
    GIcon *icon = g_content_type_get_symbolic_icon(type);
    GList *kids = gtk_container_get_children(GTK_CONTAINER(tile));
    if (kids && icon) {
        gtk_image_set_from_gicon(GTK_IMAGE(kids->data), icon, GTK_ICON_SIZE_BUTTON);
        gtk_image_set_pixel_size(GTK_IMAGE(kids->data), 18);
    }
    g_list_free(kids);
    g_object_unref(icon);
    GtkWidget *end = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

    GAppInfo *app = g_app_info_get_default_for_type(type, FALSE);
    GtkWidget *button = gtk_button_new();
    GtkWidget *inside = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign(inside, GTK_ALIGN_START);
    if (app && g_app_info_get_icon(app))
        gtk_box_pack_start(GTK_BOX(inside), gtk_image_new_from_gicon(g_app_info_get_icon(app), GTK_ICON_SIZE_MENU),
                           FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(inside), gtk_label_new(app ? g_app_info_get_display_name(app) : "Choose…"), FALSE,
                       FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), inside);
    g_object_set_data_full(G_OBJECT(button), "type", g_strdup(type), g_free);
    g_autofree char *accessible = g_strdup_printf("App for %s", description);
    atk_object_set_name(gtk_widget_get_accessible(button), accessible);
    g_signal_connect(button, "clicked", G_CALLBACK(change_type), t);
    gtk_widget_set_size_request(button, 200, -1);
    g_clear_object(&app);
    if (changed) {
        GtkWidget *reset = gtk_button_new_from_icon_name("edit-undo-symbolic", GTK_ICON_SIZE_BUTTON);
        gtk_widget_set_tooltip_text(reset, "Use the system default");
        g_autofree char *spoken = g_strdup_printf("Use the system default for %s", description);
        atk_object_set_name(gtk_widget_get_accessible(reset), spoken);
        gtk_style_context_add_class(gtk_widget_get_style_context(reset), "flat");
        g_object_set_data_full(G_OBJECT(reset), "type", g_strdup(type), g_free);
        g_signal_connect(reset, "clicked", G_CALLBACK(reset_type), t);
        gtk_box_pack_start(GTK_BOX(end), reset, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(end), button, FALSE, FALSE, 0);
    fg_icon_row(t->list, tile, title, g_str_equal(title, type) ? NULL : type, end, FALSE);
}

enum { SHOWN = 40 };

static void fill_types(TypeList *t) {
    GList *old = gtk_container_get_children(GTK_CONTAINER(t->list));
    for (GList *p = old; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(old);
    const char *query = gtk_entry_get_text(GTK_ENTRY(t->entry));
    g_autoptr(GHashTable) changed = changed_types();
    /* Without a search the list holds the types the user changed; a search finds any type. */
    gtk_label_set_text(GTK_LABEL(t->heading), *query ? "Matching file types" : "Changed by you");
    guint found = 0;
    for (guint i = 0; i < t->types->len; i++) {
        const char *type = t->types->pdata[i];
        gboolean mine = g_hash_table_contains(changed, type);
        if (!*query && !mine)
            continue;
        g_autofree char *description = g_content_type_get_description(type);
        if (*query && !g_str_match_string(query, description, TRUE) && !strstr(type, query))
            continue;
        if (found++ >= SHOWN)
            continue;
        type_row(t, type, mine);
    }
    if (!found && *query)
        fg_row(t->list, "No matching file types", "Try a name such as “JPEG”, or a type such as image/jpeg.", NULL);
    else if (!found)
        fg_row(t->list, "Every file type opens with its usual app",
               "Search above to choose another app for a kind of file.", NULL);
    g_autofree char *more = found > SHOWN ? g_strdup_printf("Showing %d of %u. Type to narrow the list.", SHOWN, found)
                                          : NULL;
    gtk_label_set_text(GTK_LABEL(t->more), more ? more : "");
    gtk_widget_set_visible(t->more, more != NULL);
    gtk_widget_show_all(t->list);
}

static char *pending_query; /* a file-type search carried over from the main settings search */
static gboolean showing_types; /* the File types subpage is shown */

static void back_to_apps(void) {
    showing_types = FALSE;
}
static void open_sub(const char *sub) {
    showing_types = g_str_equal(sub, "types");
}
static void types_clicked(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    showing_types = TRUE;
    fg_rebuild();
}

/* How many file types some installed app opens match the query, for the main settings search. */
unsigned fg_default_apps_count_types(const char *query) {
    static GPtrArray *types;
    if (!types)
        types = known_types();
    unsigned found = 0;
    for (guint i = 0; i < types->len; i++) {
        const char *type = types->pdata[i];
        g_autofree char *description = g_content_type_get_description(type);
        if (g_str_match_string(query, description, TRUE) || strstr(type, query))
            found++;
    }
    return found;
}

void fg_default_apps_show_types(const char *query) {
    g_free(pending_query);
    pending_query = g_strdup(query);
    showing_types = TRUE;
}

static void types_search(GtkSearchEntry *entry, gpointer data) {
    (void)entry;
    fill_types(data);
}

static void types_page(GtkWidget *body) {
    fg_detail_header("File types", back_to_apps);
    GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_pack_start(GTK_BOX(body), section, FALSE, FALSE, 0);
    TypeList *t = g_new0(TypeList, 1);
    t->types = known_types();
    t->entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(t->entry), "Search file types, such as JPEG or image/png");
    atk_object_set_name(gtk_widget_get_accessible(t->entry), "Search file types");
    gtk_box_pack_start(GTK_BOX(section), t->entry, FALSE, FALSE, 0);
    GtkWidget *group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_margin_top(group, 11);
    t->heading = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(t->heading), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(t->heading), "fg-group-title");
    gtk_box_pack_start(GTK_BOX(group), t->heading, FALSE, FALSE, 0);
    t->list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(t->list), "fg-card");
    gtk_box_pack_start(GTK_BOX(group), t->list, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(section), group, FALSE, FALSE, 0);
    t->more = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(t->more), "fg-detail");
    gtk_box_pack_start(GTK_BOX(section), t->more, FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(section), "types", t, type_list_free);
    if (pending_query) {
        gtk_entry_set_text(GTK_ENTRY(t->entry), pending_query);
        g_clear_pointer(&pending_query, g_free);
    }
    g_signal_connect(t->entry, "search-changed", G_CALLBACK(types_search), t);
    fill_types(t);
    gtk_widget_grab_focus(t->entry);
}

void fg_default_apps_page(GtkWidget *body, gboolean indexing) {
    fg_subpages(DEFAULT_APPS, open_sub);
    if (showing_types && !indexing) {
        types_page(body);
        return;
    }
    GtkWidget *card = fg_group(body, "Apps");
    for (guint i = 0; i < G_N_ELEMENTS(categories); i++) {
        const Category *c = &categories[i];
        GtkWidget *chooser = gtk_app_chooser_button_new(c->types[0]);
        gtk_app_chooser_button_set_show_default_item(GTK_APP_CHOOSER_BUTTON(chooser), TRUE);
        gtk_app_chooser_button_set_show_dialog_item(GTK_APP_CHOOSER_BUTTON(chooser), TRUE);
        gtk_widget_set_size_request(chooser, 230, -1);
        g_signal_connect(chooser, "changed", G_CALLBACK(choose_category), (gpointer)c);
        g_signal_connect(chooser, "scroll-event", G_CALLBACK(pass_scroll), NULL);
        atk_object_set_name(gtk_widget_get_accessible(chooser), c->title);
        fg_icon_row(card, fg_tile(c->icon, c->tint), c->title, c->detail, chooser, FALSE);
    }
    GtkWidget *terminal = terminal_choice();
    gtk_widget_set_size_request(terminal, 230, -1);
    g_signal_connect(terminal, "scroll-event", G_CALLBACK(pass_scroll), NULL);
    atk_object_set_name(gtk_widget_get_accessible(terminal), "Terminal");
    fg_icon_row(card, fg_tile("utilities-terminal-symbolic", "graphite"), "Terminal",
                "Opened by Super+Return and by apps that start a terminal", terminal, FALSE);

    card = fg_group(body, "File types");
    guint changed = indexing ? 0 : g_hash_table_size(changed_types());
    g_autofree char *detail = changed ? g_strdup_printf("%u chosen by you. Choose the app for any kind of file.", changed)
                                      : g_strdup("Choose the app for any kind of file.");
    GtkWidget *row = fg_icon_row(card, fg_tile("text-x-generic-symbolic", "gray"), "Open a file type with another app",
                                 detail, fg_chevron(), TRUE);
    g_signal_connect(row, "clicked", G_CALLBACK(types_clicked), NULL);
}
