/* Settings > Keyboard > App shortcuts: the shortcuts apps asked to use while another app has the focus, such
 * as Discord's push to talk, through the GlobalShortcuts portal (src/portal). Each can be turned off or
 * forgotten; xdg-desktop-portal-stillo notices the change in ~/.config/stillo/app-shortcuts.ini at once. */
#include "settings.h"
#include "app-shortcuts.h"
#include <gio/gdesktopappinfo.h>

static GFileMonitor *monitor;
static gboolean saving;

static void changed_on_disk(GFileMonitor *m, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)m, (void)file, (void)other, (void)data;
    if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_CREATED &&
        event != G_FILE_MONITOR_EVENT_DELETED && event != G_FILE_MONITOR_EVENT_RENAMED &&
        event != G_FILE_MONITOR_EVENT_MOVED_IN)
        return;
    if (saving) return;
    if (fg_settings_page == KEYBOARD) fg_refresh_later();
}

static void save(GKeyFile *file) {
    saving = TRUE;
    fg_app_shortcuts_save(file);
    saving = FALSE;
}

static void allowed_toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer group) {
    (void)spec;
    g_autoptr(GKeyFile) file = fg_app_shortcuts_load();
    g_key_file_set_boolean(file, group, "allowed", gtk_switch_get_active(toggle));
    save(file);
}

static void forget(GtkButton *button, gpointer group) {
    (void)button;
    g_autoptr(GKeyFile) file = fg_app_shortcuts_load();
    g_key_file_remove_group(file, group, NULL);
    save(file);
    fg_rebuild();
}

static void free_group(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static GtkWidget *app_icon(const char *app) {
    g_autofree char *id = g_strconcat(app, ".desktop", NULL);
    g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(id);
    GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
    if (!icon) return fg_tile("input-keyboard-symbolic", "gray");
    GtkWidget *image = gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 28);
    gtk_widget_set_valign(image, GTK_ALIGN_CENTER);
    return image;
}

void fg_app_shortcuts_section(GtkWidget *body) {
    if (!monitor) {
        g_autofree char *path = fg_app_shortcuts_path();
        g_autoptr(GFile) file = g_file_new_for_path(path);
        monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
        if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(changed_on_disk), NULL);
    }
    GtkWidget *card = fg_group(body, "App shortcuts");
    g_autoptr(GKeyFile) file = fg_app_shortcuts_load();
    gsize count = 0;
    g_auto(GStrv) groups = g_key_file_get_groups(file, &count);
    for (gsize i = 0; i < count; ++i) {
        const char *group = groups[i];
        g_autofree char *app = g_key_file_get_string(file, group, "app", NULL);
        g_autofree char *name = g_key_file_get_string(file, group, "app-name", NULL);
        g_autofree char *what = g_key_file_get_string(file, group, "description", NULL);
        g_autofree char *trigger = g_key_file_get_string(file, group, "trigger", NULL);
        g_autofree char *label = fg_shortcut_label(trigger);
        gboolean allowed = g_key_file_get_boolean(file, group, "allowed", NULL);
        g_autofree char *title = g_strdup_printf("%s: %s", name && *name ? name : app ? app : "App",
                                                 what && *what ? what : group);
        g_autofree char *detail = g_strdup_printf("%s · %s", label ? label : "No key set",
                                                  allowed ? "works in every app" : "only while the app is in front");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *remove = gtk_button_new_from_icon_name("user-trash-symbolic", GTK_ICON_SIZE_BUTTON);
        gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(remove, "Forget: the app asks again next time");
        g_autofree char *spoken_forget = g_strdup_printf("Forget %s", title);
        atk_object_set_name(gtk_widget_get_accessible(remove), spoken_forget);
        g_signal_connect_data(remove, "clicked", G_CALLBACK(forget), g_strdup(group), free_group, 0);
        gtk_box_pack_start(GTK_BOX(line), remove, FALSE, FALSE, 0);
        GtkWidget *toggle = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(toggle), allowed);
        gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
        g_autofree char *spoken = g_strdup_printf("Allow %s in every app", title);
        atk_object_set_name(gtk_widget_get_accessible(toggle), spoken);
        g_signal_connect_data(toggle, "notify::active", G_CALLBACK(allowed_toggled), g_strdup(group),
                              free_group, 0);
        gtk_box_pack_start(GTK_BOX(line), toggle, FALSE, FALSE, 0);
        fg_icon_row(card, app_icon(app ? app : ""), title, detail, line, FALSE);
    }
    if (count == 0)
        fg_row(card, "No app has asked yet", "Apps such as Discord can ask to use a shortcut, like push to talk, "
                                             "while you work in another app.", NULL);
    GtkWidget *hint = gtk_label_new("An app learns only when you press and release its shortcut, nothing else you "
                                    "type, and the keys keep working in the app you are using. Change the key "
                                    "in the app itself; it asks again.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);
}
