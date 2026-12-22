#ifndef STILLO_SHELL_H
#define STILLO_SHELL_H

#include "../core/palette.h"
#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>

/* Each component owns its rules. main.c groups the static sheets by GTK provider priority. */
extern const char fg_clipboard_notice_css[], fg_dock_css[], fg_notification_css[], fg_status_css[];

/* True inside a Stillo session. XDG_CURRENT_DESKTOP is "Stillo:GNOME" there (the GNOME entry lets browsers and
 * Electron apps find the GNOME Keyring), and "Stillo" in older sessions and labs. */
static inline gboolean fg_stillo_session(void) {
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    return desktop && (g_str_equal(desktop, "Stillo") || g_str_has_prefix(desktop, "Stillo:"));
}

gboolean fg_shell_launch(GAppInfo *app, GtkWidget *from);
void fg_hover_probe_install(GtkWidget *bar, GtkWidget *launcher, GdkMonitor *monitor);
void fg_launcher_toggle(GdkMonitor *monitor);
void fg_launcher_close(void);
void fg_launcher_init(GDBusConnection *bus);
/* Previews of the windows on one monitor (every window when monitor is NULL); NULL when there are none. */
GtkWidget *fg_x11_previews_new(GdkMonitor *monitor);
void fg_x11_previews_set_viewport(GtkWidget *previews, int width, int height);
GtkWidget *fg_x11_previews_first(GtkWidget *previews);
gboolean fg_draw_overview_wallpaper(GtkWidget *widget, cairo_t *cr, gpointer data);
void fg_paint_wallpaper_thumb(GtkWidget *widget, cairo_t *cr, double width, double height);
void fg_tray_init(GDBusConnection *bus);
GtkWidget *fg_tray_view_new(void);
void fg_xsettings_publish(const char *theme, const char *icons, const char *buttons, gboolean animations);
void fg_plugins_init(void);
void fg_plugin_search_start(const char *text, GtkWidget *list, void (*done)(void));
void fg_plugin_search_cancel(void);
gboolean fg_plugin_search_pending(void);
gboolean fg_plugin_search_activate(GtkListBoxRow *row);
/* Plugin quick settings (quick-settings.c), shown as pills in the status panel. */
typedef struct {
    char *provider, *id, *label, *icon, *subtitle;
    gboolean active;
    GPtrArray *entries; /* FgQuickEntry, or NULL when the plugin offers no submenu */
} FgQuickItem;
typedef struct {
    char *id, *label, *icon;
    gboolean checked;
} FgQuickEntry;
void fg_quick_settings_init(void (*changed)(void));
GPtrArray *fg_quick_settings_items(void); /* FgQuickItem, owned by quick-settings.c */
void fg_quick_settings_set_active(FgQuickItem *item, gboolean active);
void fg_quick_settings_activate_entry(FgQuickItem *item, const char *entry);
/* The top bar's status pill and its quick settings panel (status-panel.c). */
GtkWidget *fg_status_button_new(GdkMonitor *monitor);
void fg_status_panel_close(void);
/* Night Light: warms the displays through their gamma ramps (night-light.c). */
void fg_night_light_init(void);
gboolean fg_night_light_supported(void);
/* Wraps the bar's clock label in the button that opens the notification center on that monitor. */
GtkWidget *fg_notification_center_button(GdkMonitor *monitor, GtkWidget *clock);
void fg_notification_center_close(void);
/* Clear click catchers over every output but one while a Wayland popup is open (outside-catcher.c). */
typedef struct FgOutsideCatcher FgOutsideCatcher;
FgOutsideCatcher *fg_outside_catcher_new(GdkMonitor *except, void (*close)(void));
void fg_outside_catcher_free(FgOutsideCatcher *catcher);
/* Calendar events from stillo-calendar, for the notification center's month (calendar-events.c). */
typedef struct {
    char *title, *location, *calendar, *color;
    gint64 start, end;
    gboolean all_day;
} FgCalendarEvent;
void fg_calendar_events_init(void (*changed)(void));
void fg_calendar_events_show(gint64 from, gint64 to);
GPtrArray *fg_calendar_events_between(gint64 from, gint64 to); /* borrowed events; free the array only */
/* Notification banners: writes the dunst drop-in from Settings > Notifications and the light or dark mode. */
void fg_banners_init(gboolean light, const FgPalette *palette);
void fg_banners_set_look(gboolean light, const FgPalette *palette);
/* An app sent a notification: Settings > Notifications lists it from then on (banners.c). */
void fg_banners_record(const char *appname, const char *entry);
guint fg_notification_unseen_for(const char *app, gint64 since);
typedef struct {
    gint64 count;
    double progress;
    gboolean show_progress, urgent;
} FgBadge;
void fg_badges_init(void);
void fg_badges_watch(void (*callback)(gpointer), gpointer data);
void fg_badges_unwatch(gpointer data);
FgBadge fg_badge_for(GAppInfo *app, const char *window_id);
void fg_badge_seen(GAppInfo *app);
void fg_notification_watch_unseen(void (*callback)(gpointer), gpointer data);
void fg_plugin_shortcuts_init(void);
/* Removes hidden characters from copied text (clipboard-guard.c), per Settings > Clipboard. */
gboolean fg_clipboard_guard_supported(void);
void fg_clipboard_guard_init(void);
/* Media keys and headset buttons to the MPRIS player in use (media-keys.c), published with the plugin shortcuts. */
void fg_media_keys_init(GDBusConnection *bus);
const char *fg_media_keys_prefix(void);
void fg_media_keys_publish(GVariantBuilder *active, GPtrArray *taken);
void fg_media_keys_press(const char *action);
const char *fg_monitor_connector(GdkMonitor *monitor);
/* Desktop widgets from plugins (desktop-widgets.c), drawn on each display's wallpaper window. */
void fg_desktop_widgets_init(GDBusConnection *bus);
void fg_desktop_widgets_attach(GdkMonitor *monitor, GtkWidget *background);
void fg_desktop_widgets_detach(GdkMonitor *monitor);
void fg_desktop_widgets_restyle(void);
/* Whether a plugin's top-bar items are hidden because it shows on the desktop only. */
gboolean fg_desktop_widgets_hides_top_bar(const char *plugin);
gboolean fg_desktop_widgets_locked(void);
void fg_desktop_widgets_set_locked(gboolean lock);
/* The softened wallpaper under widget, in its coordinates (main.c); FALSE when it is not on a wallpaper. */
gboolean fg_paint_desktop_glass(GtkWidget *widget, cairo_t *cr);
gboolean fg_shell_light(void);
void fg_xsettings_set_dpi(int dpi);
void fg_xsettings_set_font(const char *font, const char *antialiasing, const char *hint, const char *rgba);
void fg_xsettings_set_scale(int window_scale, int unscaled_dpi);
void fg_access_init(void (*restyle_shell)(void));
gboolean fg_access_high_contrast(void);
double fg_access_text_scale(void);
GtkWidget *fg_session_button_new(void);
typedef enum { FG_SESSION_LOG_OUT, FG_SESSION_RESTART, FG_SESSION_RESTORE, FG_SESSION_POWER_OFF } FgSessionAction;
void fg_session_lock(void);
void fg_session_request(FgSessionAction action);
void fg_session_init(void);
typedef struct FgDock FgDock;
FgDock *fg_dock_new(GdkMonitor *monitor);
void fg_dock_free(FgDock *dock);
void fg_dock_set_light(FgDock *dock, gboolean light);
/* Space the dock keeps free at the bottom of this monitor, in logical pixels. */
int fg_dock_bottom_space(GdkMonitor *monitor);
/* The room the overview leaves for this monitor's dock on each side, in logical pixels: the bar and its magnified
 * icons, also when the dock hides itself (it comes up over the overview). */
GtkBorder fg_dock_overview_room(GdkMonitor *monitor);
/* A menu styled like the dock's context menu, and one of its rows (icon column, label). */
GtkWidget *fg_dock_menu_new(void);
GtkWidget *fg_dock_menu_row(GtkWidget *menu, const char *label, const char *icon);

#endif
