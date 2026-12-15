#ifndef STILLO_SETTINGS_H
#define STILLO_SETTINGS_H
#include <gtk/gtk.h>
typedef enum {
    APPEARANCE,
    DISPLAYS,
    SOUND,
    NETWORK,
    WIFI,
    VPN,
    BLUETOOTH,
    PHONE,
    POWER,
    DRIVERS,
    NOTIFICATIONS,
    LOCK_SCREEN,
    LOGIN_SCREEN,
    MULTITASKING,
    DOCK,
    WIDGETS,
    KEYBOARD,
    TRACKPAD,
    ACCESSIBILITY,
    CLIPBOARD,
    TERMINAL,
    NOTES,
    SEARCH,
    PLUGINS,
    DEFAULT_APPS,
    APPS,
    USERS,
    ACCOUNTS,
    AGENT,
    BACKUP,
    SOFTWARE_UPDATE,
    SYSTEM,
    PAGE_COUNT
} Page;
extern GtkWindow *fg_settings_window;
extern Page fg_settings_page;
GtkWidget *fg_group(GtkWidget *body, const char *title);
void fg_row(GtkWidget *group, const char *title, const char *detail, GtkWidget *control);
void fg_card_add(GtkWidget *group, GtkWidget *row);
/* Rows that lead with an icon tile. A tint is NULL (grey), "active" (the accent) or a colour such as "blue".
 * A clickable row is a button, returned so that the page can connect its "clicked"; a trailing control
 * sits beside it. */
GtkWidget *fg_tile(const char *icon, const char *tint);
GtkWidget *fg_icon_row(GtkWidget *group, GtkWidget *tile, const char *title, const char *detail,
                       GtkWidget *trailing, gboolean clickable);
GtkWidget *fg_chevron(void);
GtkWidget *fg_check(gboolean shown);
/* Subpages: fg_detail_header shows one in place of the page, with a button back. While the search index is
 * built, fg_index_sub names the subpage that shows the rows that follow, and fg_subpages lets a search
 * result open it. */
void fg_detail_header(const char *title, void (*back)(void));
void fg_detail_header_from(const char *title, const char *parent_title, void (*back)(void));
gboolean fg_indexing(void);
void fg_index_sub(const char *sub);
void fg_subpages(Page page, void (*open)(const char *sub));
/* Runs once when another page is chosen, such as to stop a Bluetooth search. */
void fg_on_leave(void (*hook)(void));
void fg_tool(GtkWidget *group, const char *title, const char *detail, const char *program);
void fg_error(const char *message);
void fg_rebuild(void);
void fg_refresh_later(void);
void fg_network_page(GtkWidget *body, Page page);
void fg_devices_page(GtkWidget *body, Page page);
void fg_phone_page(GtkWidget *body, GSettings *desktop);
void fg_sound_page(GtkWidget *body);
void fg_notifications_page(GtkWidget *body, GSettings *desktop);
void fg_lock_screen_page(GtkWidget *body, GSettings *desktop);
void fg_login_screen_page(GtkWidget *body);
void fg_plugins_page(GtkWidget *body, GSettings *desktop);
/* Open the page of one plugin when Settings > Plugins is shown next (stillo-settings --plugin ID). */
void fg_plugins_select(const char *id);
/* Settings > Widgets (widgets.c): where plugin widgets sit on the desktop and which ones show. */
void fg_widgets_page(GtkWidget *body);
void fg_widgets_select(const char *plugin);
/* A "Top bar | Desktop | Both" control for a plugin that offers a top-bar item and desktop widgets. */
GtkWidget *fg_widget_placement_control(const char *plugin);
/* A button's "clicked": shows Settings > Widgets with the plugin's page open (data is the plugin ID). */
void fg_widgets_open_for(GtkButton *button, gpointer plugin);
/* Shows another page, as choosing it in the sidebar does. */
void fg_show_page(Page page);
void fg_accounts_page(GtkWidget *body, gboolean indexing);
/* Settings > Users (users.c): the person's picture, name and password, and other people's accounts. */
void fg_users_page(GtkWidget *body);
/* The top of the sidebar: the person's picture and name, as on a Mac. */
GtkWidget *fg_users_sidebar_line(void);
/* Login Screen (loginscreen.c) helpers for automatic login from Settings > Users. */
gboolean fg_login_screen_in_use(void);
char *fg_login_screen_autologin_user(void);
void fg_login_screen_set_autologin(const char *user);
void fg_clipboard_page(GtkWidget *body, GSettings *prefs);
/* Settings > Terminal (terminal.c): Stillo Terminal's options, when the stillo-terminal package is installed. */
void fg_terminal_page(GtkWidget *body);
gboolean fg_terminal_available(void);
void fg_notes_page(GtkWidget *body);
gboolean fg_notes_available(void);
void fg_shortcuts_page(GtkWidget *body);
/* Settings > Software Update (updates.c): only on Stillo Linux, where the stillo-updates package is installed. */
void fg_updates_page(GtkWidget *body);
gboolean fg_updates_available(void);
/* Settings > Drivers (drivers.c): hardware and drivers, shown when the stillo-drivers package is installed. */
void fg_drivers_page(GtkWidget *body);
gboolean fg_drivers_available(void);
/* Recommended driver changes, or -1 while unknown (the reading runs in the background and rebuilds the page). */
int fg_drivers_pending(void);
/* Settings > Backup (backup.c): file backups and restore points, when the stillo-backup package is installed. */
void fg_backup_page(GtkWidget *body);
gboolean fg_backup_available(void);
/* Settings > Agent, shown only when the optional stillo-agent package is installed (agent.c). */
void fg_agent_page(GtkWidget *body);
gboolean fg_agent_available(void);
void fg_multitasking_page(GtkWidget *body, GSettings *desktop);
/* Settings > Multitasking: the Alt+Tab window switcher (switcher.c). */
void fg_switcher_section(GtkWidget *body);
void fg_accessibility_page(GtkWidget *body, GSettings *desktop);
void fg_trackpad_page(GtkWidget *body, GSettings *desktop);
void fg_dock_page(GtkWidget *body);
void fg_font_rows(GtkWidget *group, GSettings *interface);
void fg_background_section(GtkWidget *body, GSettings *interface, gboolean indexing);
void fg_default_apps_page(GtkWidget *body, gboolean indexing);
void fg_apps_page(GtkWidget *body);
void fg_apps_select(const char *desktop_id);
unsigned fg_default_apps_count_types(const char *query);
void fg_default_apps_show_types(const char *query);
void fg_set_property(GDBusConnection *bus, const char *service, const char *path, const char *interface,
                     const char *key, GVariant *value);
#endif
