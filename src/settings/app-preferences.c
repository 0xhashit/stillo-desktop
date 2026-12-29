/* Local host for the same page that stillo-settings shows. No shell, plugin host or Settings
 * process is needed outside Stillo. The app has one preferences window across its main windows. */
#define G_SETTINGS_ENABLE_BACKEND
#include "app-preferences.h"
#include <gio/gsettingsbackend.h>
#include <glib/gstdio.h>

GtkWindow *fg_settings_window;
Page fg_settings_page;
static GtkWidget *pages, *main_page, *detail_page, *header, *back;
static const char *page_title;
static void (*build_page)(GtkWidget *);
static void (*leave_detail)(void), (*leave_page)(void);
static guint refresh;

gboolean fg_stillo_session(void) {
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    g_auto(GStrv) names = g_strsplit(desktop ? desktop : "", ":", -1);
    for (guint i = 0; names[i]; i++)
        if (g_ascii_strcasecmp(names[i], "Stillo") == 0) return TRUE;
    return FALSE;
}

/* A downloaded binary may have no installed schema, or an older one. GLib maps compiled
 * schemas from a directory. Unlink our private copy as soon as it has been mapped. */
static GSettingsSchema *app_schema(const char *id) {
    GSettingsSchemaSource *system = g_settings_schema_source_get_default();
    if (system && fg_stillo_session()) {
        GSettingsSchema *installed = g_settings_schema_source_lookup(system, id, TRUE);
        if (installed) return installed;
    }
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) data = g_resources_lookup_data("/org/stillo/app/gschemas.compiled", 0, &error);
    g_autofree char *dir = data ? g_dir_make_tmp("stillo-schema-XXXXXX", &error) : NULL;
    if (dir) {
        g_autofree char *path = g_build_filename(dir, "gschemas.compiled", NULL);
        g_autoptr(GSettingsSchemaSource) source = NULL;
        if (g_file_set_contents(path, g_bytes_get_data(data, NULL), g_bytes_get_size(data), &error))
            source = g_settings_schema_source_new_from_directory(dir, system, TRUE, &error);
        g_unlink(path);
        g_rmdir(dir);
        if (source) {
            GSettingsSchema *local = g_settings_schema_source_lookup(source, id, FALSE);
            if (local) return local;
        }
    }
    g_warning("Cannot load %s: %s", id, error ? error->message : "missing embedded schema");
    return NULL;
}

GSettings *fg_app_settings(const char *id) {
    g_autoptr(GSettingsSchema) schema = app_schema(id);
    if (!schema) return NULL;
    if (fg_stillo_session()) return g_settings_new_full(schema, NULL, NULL);

    /* Stillo's dconf profile inherits the user database. Keep standalone preferences
     * out of both databases, even when the two sessions share a home directory. */
    const char *app = strrchr(id, '.') + 1;
    g_autofree char *file = g_build_filename(g_get_user_config_dir(), "stillo", app, "preferences.ini", NULL);
    GSettingsBackend *backend = g_keyfile_settings_backend_new(file, g_settings_schema_get_path(schema), "Preferences");
    GSettings *settings = g_settings_new_full(schema, backend, NULL);
    g_object_unref(backend);
    return settings;
}

/* Keep the AppImage's private libraries and data out of external programs. */
char **fg_host_environment(void) {
    char **env = g_get_environ();
    if (!g_getenv("STILLO_PORTABLE_ROOT")) return env;
    const char *vars[] = {"XDG_DATA_DIRS", "GIO_MODULE_DIR", "GDK_PIXBUF_MODULE_FILE",
                          "FONTCONFIG_FILE", "FONTCONFIG_PATH", "LD_LIBRARY_PATH", NULL};
    for (int i = 0; vars[i]; i++) {
        g_autofree char *saved = g_strconcat("STILLO_ORIGINAL_", vars[i], NULL);
        const char *value = g_getenv(saved);
        env = value && *value ? g_environ_setenv(env, vars[i], value, TRUE) : g_environ_unsetenv(env, vars[i]);
        env = g_environ_unsetenv(env, saved);
    }
    env = g_environ_unsetenv(env, "STILLO_PORTABLE_ROOT");
    env = g_environ_unsetenv(env, "APPDIR");
    env = g_environ_unsetenv(env, "APPIMAGE");
    env = g_environ_unsetenv(env, "APPIMAGE_EXTRACT_AND_RUN");
    return env;
}

void fg_on_leave(void (*hook)(void)) {
    leave_page = hook;
}

void fg_detail_header(const char *title, void (*leave)(void)) {
    fg_detail_header_from(title, NULL, leave);
}

void fg_detail_header_from(const char *title, const char *parent_title, void (*leave)(void)) {
    g_autofree char *tooltip = parent_title ? g_strdup_printf("Back to %s", parent_title) : g_strdup("Back");
    gtk_widget_set_tooltip_text(back, tooltip);
    leave_detail = leave;
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), title);
    gtk_widget_show(back);
}

static void show_main_page(void) {
    gtk_widget_hide(back);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), page_title);
    gtk_stack_set_visible_child(GTK_STACK(pages), main_page);
    if (detail_page) gtk_widget_destroy(detail_page);
    detail_page = NULL;
}

void fg_rebuild(void) {
    if (!fg_settings_window) return;
    /* Keep the parent page and its accessible controls alive while viewing shortcuts. */
    leave_detail = NULL;
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 20);
    gtk_container_set_border_width(GTK_CONTAINER(body), 20);
    build_page(body);
    GtkWidget **page = leave_detail ? &detail_page : &main_page;
    if (!*page) {
        *page = gtk_scrolled_window_new(NULL, NULL);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(*page), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_container_add(GTK_CONTAINER(pages), *page);
    } else {
        gtk_widget_destroy(gtk_bin_get_child(GTK_BIN(*page)));
    }
    gtk_container_add(GTK_CONTAINER(*page), body);
    gtk_widget_show_all(*page);
    if (leave_detail) gtk_stack_set_visible_child(GTK_STACK(pages), *page);
    else show_main_page();
}

static gboolean refresh_now(gpointer unused) {
    (void)unused;
    if (gtk_grab_get_current()) return G_SOURCE_CONTINUE;
    refresh = 0;
    fg_rebuild();
    return G_SOURCE_REMOVE;
}

void fg_refresh_later(void) {
    if (fg_settings_window && !refresh) refresh = g_timeout_add(120, refresh_now, NULL);
}

static void go_back(GtkButton *button, gpointer unused) {
    (void)button; (void)unused;
    if (!leave_detail) return;
    /* The handler may navigate to an intermediate page (Mail > Add Account). */
    void (*go)(void) = leave_detail;
    leave_detail = NULL;
    go();
    if (!leave_detail && detail_page) show_main_page();
}

static gboolean key_pressed(GtkWidget *window, GdkEventKey *event, gpointer unused) {
    (void)unused;
    if (event->keyval != GDK_KEY_Escape) return FALSE;
    if (leave_detail) go_back(NULL, NULL);
    else gtk_window_close(GTK_WINDOW(window));
    return TRUE;
}

static void closed(GtkWidget *window, gpointer unused) {
    (void)window; (void)unused;
    if (leave_page) leave_page();
    else if (leave_detail) leave_detail();
    fg_settings_page = PAGE_COUNT;
    leave_page = leave_detail = NULL;
    if (refresh) g_source_remove(refresh);
    refresh = 0;
    main_page = detail_page = NULL;
    fg_settings_window = NULL;
}

static void install_style(void) {
    static gboolean installed;
    if (installed) return;
    installed = TRUE;
    g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css,
        ".fg-prefs .fg-group-title { font-weight: bold; margin-bottom: 5px; }"
        ".fg-prefs .fg-card { background: @theme_base_color; border: 1px solid alpha(@theme_fg_color,0.14); border-radius: 12px; }"
        ".fg-prefs .fg-row, .fg-prefs .fg-choice { padding: 11px 15px; }"
        ".fg-prefs .fg-detail { color: alpha(@theme_fg_color,0.72); font-size: 0.92em; }"
        ".fg-prefs .fg-card separator { background: alpha(@theme_fg_color,0.09); min-height: 1px; }"
        ".fg-prefs flowboxchild { padding: 6px; border-radius: 10px; }"
        ".fg-prefs flowboxchild:selected { background: alpha(@theme_selected_bg_color,0.16);"
        " box-shadow: inset 0 0 0 2px @theme_selected_bg_color; color: @theme_fg_color; }"
        ".fg-prefs button.fg-recording { background: @theme_selected_bg_color; color: @theme_selected_fg_color; }",
        -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

void fg_open_preferences(GtkWindow *parent, Page page, const char *slug, const char *title,
                         void (*build)(GtkWidget *body)) {
    if (fg_stillo_session()) {
        const char *argv[] = {"stillo-settings", "--page", slug, NULL};
        g_autoptr(GError) error = NULL;
        g_auto(GStrv) env = fg_host_environment();
        if (!g_spawn_async(NULL, (char **)argv, env, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error)) {
            GtkWidget *dialog = gtk_message_dialog_new(parent, GTK_DIALOG_DESTROY_WITH_PARENT,
                GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "Could not open Stillo Settings");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", error->message);
            g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
            gtk_widget_show(dialog);
        }
        return;
    }
    if (fg_settings_window) {
        gtk_window_set_transient_for(fg_settings_window, parent);
        gtk_window_present(fg_settings_window);
        return;
    }
    install_style();
    build_page = build;
    page_title = title;
    fg_settings_page = page;
    fg_settings_window = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
    GtkWidget *window = GTK_WIDGET(fg_settings_window);
    gtk_window_set_title(fg_settings_window, title);
    gtk_window_set_default_size(fg_settings_window, 720, 640);
    gtk_window_set_transient_for(fg_settings_window, parent);
    gtk_window_set_destroy_with_parent(fg_settings_window, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(window), "fg-prefs");
    header = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), title);
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    back = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(back, "Back");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), back);
    g_signal_connect(back, "clicked", G_CALLBACK(go_back), NULL);
    gtk_window_set_titlebar(fg_settings_window, header);
    gtk_widget_show(header);
    pages = gtk_stack_new();
    gtk_stack_set_homogeneous(GTK_STACK(pages), FALSE);
    gtk_container_add(GTK_CONTAINER(window), pages);
    gtk_widget_show(pages);
    g_signal_connect(window, "destroy", G_CALLBACK(closed), NULL);
    g_signal_connect_after(window, "key-press-event", G_CALLBACK(key_pressed), NULL);
    fg_rebuild();
    gtk_window_present(fg_settings_window);
}
