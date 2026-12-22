/* Shared pieces of the status panel (status-panel.c) and its backends (status-network.c, status-sound.c,
 * status-bluetooth.c). Each backend tracks its service all the time, so the bar's status pill stays current,
 * and fills the panel's pills and submenus while the panel is open. */
#ifndef STILLO_STATUS_H
#define STILLO_STATUS_H
#include "shell.h"

/* A submenu that slides open under its pill or slider. Only one is open at a time. */
typedef struct Expander Expander;
typedef void (*FillMenu)(GtkWidget *box, gpointer data);

/* One rounded toggle in the panel's grid. The backend fills these fields in sync(); the panel draws them. */
typedef struct Pill {
    const char *id;
    void (*sync)(struct Pill *pill);     /* refresh the fields below from the backend */
    void (*toggle)(struct Pill *pill);   /* main click; NULL opens the menu instead */
    FillMenu menu;                       /* NULL: no arrow */
    gpointer data;
    /* state */
    char *icon, *title, *subtitle;
    gboolean active, shown, busy;
    /* widgets while the panel is open */
    GtkWidget *root, *main, *arrow, *image, *title_label, *subtitle_label;
    Expander *expander;
} Pill;

void status_pill_register(Pill *pill);
void status_pill_unregister(Pill *pill);
void status_pill_set(Pill *pill, const char *icon, const char *title, const char *subtitle, gboolean active,
                     gboolean shown);
/* A backend's state changed: redraw the bar's icons and, when the panel is open, its pills and open menu. */
void status_changed(void);
/* Menu building blocks, styled like the rest of the panel. */
GtkWidget *status_menu_row(GtkWidget *box, const char *icon, const char *label, const char *detail, gboolean checked);
GtkWidget *status_menu_heading(GtkWidget *box, const char *text);
GtkWidget *status_menu_info(GtkWidget *box, const char *label, const char *value);
void status_menu_settings(GtkWidget *box, const char *label, const char *page);
void status_menu_separator(GtkWidget *box);
/* An entry in an open menu has the keyboard: hold refills so typing is never lost. */
gboolean status_menu_typing(void);
/* The user is dragging something in the open menu: hold refills for a moment, then refill once. */
void status_menu_hold(void);
void status_sound_step(int delta);
void status_close(void);
void status_run(const char *command_line);
GIcon *status_icon(const char *name, const char *fallback);
void status_style(GtkWidget *widget, const char *name);

/* Backends. Each init is called once; each adds its pills and updates the bar through status_changed(). */
void status_network_init(void);
const char *status_network_icon(void);   /* NULL: hide */
gboolean status_network_vpn(void);
void status_sound_init(void);
GtkWidget *status_sound_sliders(void);   /* the output and input rows with their device menus */
const char *status_sound_icon(void);
void status_bluetooth_init(void);
const char *status_bluetooth_icon(void); /* NULL while off or nothing is connected */
char *status_bluetooth_summary(void);    /* "WH-1000XM3 82%", a line per connected device, or NULL */
/* Batteries of Bluetooth devices (status-device-battery.c): what UPower knows, and the low warnings. */
void status_device_battery_init(void (*changed)(void));
gboolean status_device_battery_lookup(const char *address, int *percent, gboolean *charging);
gboolean status_device_battery_low(int percent, gboolean charging);
void status_device_battery_update(const char *address, const char *name, gboolean connected, int percent,
                                  gboolean charging);
/* The laptop battery (status-battery.c), through UPower's display device. Nothing shows without a battery. */
void status_battery_init(void);
gboolean status_battery_present(void);
double status_battery_percent(void);
gboolean status_battery_charging(void);
gboolean status_battery_show_percentage(void);
const char *status_battery_state_text(void);  /* "Charging", "On battery", "Fully charged"... */
char *status_battery_time_text(void);         /* "2 h 15 min left", "40 min until full" or NULL */
char *status_battery_summary(void);           /* "73% · Charging · 40 min until full" */
char *status_battery_duration(gint64 seconds);
GtkWidget *status_battery_glyph_new(void);    /* the drawn battery, redrawn as the charge changes */
GtkWidget *status_battery_level_new(int level, gboolean plugged);  /* the same drawing for a device's level */
void status_battery_draw(GtkWidget *widget, cairo_t *cr, double x, double y, double scale);
void status_phone_init(void);            /* the Phone pill, through Valent (phone.h) */
void fg_phone_clipboard_init(void);      /* Wayland: carry clipboard text to and from Valent on Xwayland */

/* Expanders the backends create for their sliders. */
Expander *status_expander_new(const char *title, const char *icon, FillMenu fill, gpointer data);
GtkWidget *status_expander_arrow(Expander *expander);  /* a toggle button that opens it */
GtkWidget *status_expander_revealer(Expander *expander);
#endif
