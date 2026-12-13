/* The top bar's status pill and its quick settings panel, after GNOME's quick settings but with more inside:
 *
 *   [battery]                  [screenshot] [settings] [lock] [power ▸]
 *   speaker ━━━━━━━●━━━━━ ▸    output device, per-app volume
 *   mic     ━━━━●━━━━━━━━ ▸    input device
 *   sun     ━━━━━━━━●━━━━      brightness, when the computer has a backlight
 *   ( Wi-Fi        ▸ ) ( Wired          ▸ )
 *   ( VPN          ▸ ) ( Bluetooth      ▸ )
 *   ( Power Mode   ▸ ) ( Night Light    ▸ )
 *   ( Dark Style     ) ( Do Not Disturb   )
 *   ( plugin pills, such as Keep Awake or an account switcher, with their own submenus )
 *
 * Submenus slide open under their row. Network, sound and Bluetooth live in their own files; this file owns
 * the window, the layout and the small built-in toggles (power mode, battery, brightness, Night Light, dark
 * style, Do Not Disturb, screenshots, session actions).
 *
 * Wayland: an overlay layer surface over the output's free area, so a click outside closes it. Xorg: a popup
 * under the pill with a pointer and keyboard grab, as the notification center does. */
#define _GNU_SOURCE
#include "status.h"
#include <gdk/gdkx.h>
#include <gtk-layer-shell.h>
#include <math.h>
#include <string.h>

#define WIDTH 424
#define SHADOW 30
#define BAR_HEIGHT 36
#define DUNST "org.freedesktop.Notifications"
#define DUNST_PATH "/org/freedesktop/Notifications"
#define DUNST_CMD "org.dunstproject.cmd0"
#define UPOWER "org.freedesktop.UPower"
#define DISPLAY_DEVICE "/org/freedesktop/UPower/devices/DisplayDevice"

struct Expander {
    char *title, *icon;
    FillMenu fill;
    gpointer data;
    GtkWidget *revealer, *box, *arrow, *content;
};

static GPtrArray *pills;        /* Pill, built-in first, in order */
static GPtrArray *bars;         /* the status pill in each top bar */
static GPtrArray *expanders;    /* the open panel's expanders */
static Expander *current;       /* the open submenu */
static char *reopen;            /* a pill whose menu stays open across a relayout */
static guint changed_source;
static gboolean x11;
static GDBusConnection *session_bus, *system_bus;

/* The open panel. */
static GtkWidget *window, *holder, *face, *grid, *opener;
static FgOutsideCatcher *catcher; /* clicks on the other outputs close the panel */
static GdkMonitor *panel_monitor;
static gboolean flat, closing;
static double visible, from;
static gint64 motion_start, motion_length;
static guint tick;

static void relayout(void);
static void sync_open(void);

void status_style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static void unstyle(GtkWidget *widget, const char *name) {
    gtk_style_context_remove_class(gtk_widget_get_style_context(widget), name);
}

static void set_class(GtkWidget *widget, const char *name, gboolean on) {
    if (on) status_style(widget, name);
    else unstyle(widget, name);
}

GIcon *status_icon(const char *name, const char *fallback) {
    const char *names[] = {name, fallback, NULL};
    return g_themed_icon_new_from_names((char **)names, fallback ? 2 : 1);
}

static GtkWidget *image_new(const char *name, int size) {
    GtkWidget *image = gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    return image;
}

void status_run(const char *command_line) {
    GError *error = NULL;
    /* Startup notification makes the launch carry an activation token, so an app that is already running
     * (Settings from the gear) comes to the front instead of only switching page behind other windows. */
    GAppInfo *app = g_app_info_create_from_commandline(command_line, NULL, G_APP_INFO_CREATE_SUPPORTS_STARTUP_NOTIFICATION,
                                                       &error);
    if (app) {
        GdkAppLaunchContext *context = gdk_display_get_app_launch_context(gdk_display_get_default());
        gdk_app_launch_context_set_timestamp(context, gtk_get_current_event_time());
        g_app_info_launch(app, NULL, G_APP_LAUNCH_CONTEXT(context), &error);
        g_object_unref(context);
        g_object_unref(app);
    }
    if (error) {
        g_warning("Quick settings: %s", error->message);
        g_error_free(error);
    }
}

static void destroy_child(GtkWidget *widget, gpointer data) {
    (void)data;
    gtk_widget_destroy(widget);
}

/* ---- Pills ---- */

void status_pill_register(Pill *pill) {
    g_ptr_array_add(pills, pill);
    if (pill->sync) pill->sync(pill);
    status_changed();
}

void status_pill_unregister(Pill *pill) {
    g_ptr_array_remove(pills, pill);
    status_changed();
}

void status_pill_set(Pill *pill, const char *icon, const char *title, const char *subtitle, gboolean active,
                     gboolean shown) {
    g_free(pill->icon); pill->icon = g_strdup(icon);
    g_free(pill->title); pill->title = g_strdup(title);
    g_free(pill->subtitle); pill->subtitle = g_strdup(subtitle);
    pill->active = active;
    pill->shown = shown;
}

static void draw_pill(Pill *pill) {
    if (!pill->root) return;
    gtk_image_set_from_icon_name(GTK_IMAGE(pill->image), pill->icon ? pill->icon : "emblem-system-symbolic",
                                 GTK_ICON_SIZE_BUTTON);
    gtk_label_set_text(GTK_LABEL(pill->title_label), pill->title ? pill->title : "");
    gtk_label_set_text(GTK_LABEL(pill->subtitle_label), pill->subtitle ? pill->subtitle : "");
    gtk_widget_set_visible(pill->subtitle_label, pill->subtitle && *pill->subtitle);
    set_class(pill->root, "active", pill->active);
    set_class(pill->root, "busy", pill->busy);
    AtkObject *accessible = gtk_widget_get_accessible(pill->main);
    atk_object_set_name(accessible, pill->title ? pill->title : "");
    atk_object_set_description(accessible, pill->subtitle ? pill->subtitle : "");
    gtk_widget_set_tooltip_text(pill->main, pill->subtitle && *pill->subtitle ? pill->subtitle : NULL);
}

/* ---- Expanding submenus ---- */

gboolean status_menu_typing(void) {
    if (!window || !current || !current->box) return FALSE;
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(window));
    return focus && GTK_IS_ENTRY(focus) && gtk_widget_is_ancestor(focus, current->box);
}

static void fill(Expander *e) {
    if (!e->content) return;
    gtk_container_foreach(GTK_CONTAINER(e->content), destroy_child, NULL);
    e->fill(e->content, e->data);
    gtk_widget_show_all(e->content);
}

static void expander_free(gpointer data) {
    Expander *e = data;
    g_free(e->title); g_free(e->icon); g_free(e);
}

Expander *status_expander_new(const char *title, const char *icon, FillMenu fill_menu, gpointer data) {
    Expander *e = g_new0(Expander, 1);
    e->title = g_strdup(title);
    e->icon = g_strdup(icon);
    e->fill = fill_menu;
    e->data = data;
    g_ptr_array_add(expanders, e);
    return e;
}

static void set_open(Expander *e, gboolean open, gboolean animate) {
    if (!e->revealer) return;
    if (!animate) gtk_revealer_set_transition_duration(GTK_REVEALER(e->revealer), 0);
    if (open) fill(e);
    gtk_revealer_set_reveal_child(GTK_REVEALER(e->revealer), open);
    if (!animate) gtk_revealer_set_transition_duration(GTK_REVEALER(e->revealer), 220);
    if (e->arrow) {
        set_class(e->arrow, "open", open);
        if (GTK_IS_TOGGLE_BUTTON(e->arrow) && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(e->arrow)) != open)
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->arrow), open);
    }
}

static void open_expander(Expander *e) {
    if (current == e) {
        set_open(e, FALSE, TRUE);
        current = NULL;
        return;
    }
    if (current) set_open(current, FALSE, TRUE);
    current = e;
    set_open(e, TRUE, TRUE);
}

static void arrow_clicked(GtkButton *button, gpointer data) {
    (void)button;
    open_expander(data);
}

GtkWidget *status_expander_arrow(Expander *e) {
    GtkWidget *arrow = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(arrow), GTK_RELIEF_NONE);
    gtk_container_add(GTK_CONTAINER(arrow), image_new("pan-end-symbolic", 16));
    status_style(arrow, "fg-qs-arrow");
    g_autofree char *name = g_strdup_printf("%s menu", e->title);
    atk_object_set_name(gtk_widget_get_accessible(arrow), name);
    gtk_widget_set_tooltip_text(arrow, e->title);
    g_signal_connect(arrow, "clicked", G_CALLBACK(arrow_clicked), e);
    e->arrow = arrow;
    return arrow;
}

static void expander_gone(GtkWidget *widget, gpointer data) {
    (void)widget;
    Expander *e = data;
    e->revealer = e->box = e->content = e->arrow = NULL;
}

GtkWidget *status_expander_revealer(Expander *e) {
    e->revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(e->revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    gtk_revealer_set_transition_duration(GTK_REVEALER(e->revealer), 220);
    e->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    status_style(e->box, "fg-qs-menu");
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    status_style(head, "fg-qs-menu-head");
    GtkWidget *badge = image_new(e->icon ? e->icon : "emblem-system-symbolic", 16);
    status_style(badge, "fg-qs-menu-badge");
    gtk_box_pack_start(GTK_BOX(head), badge, FALSE, FALSE, 0);
    GtkWidget *title = gtk_label_new(e->title);
    status_style(title, "fg-qs-menu-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_box_pack_start(GTK_BOX(head), title, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(e->box), head, FALSE, FALSE, 0);
    e->content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_box_pack_start(GTK_BOX(e->box), e->content, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(e->revealer), e->box);
    g_signal_connect(e->revealer, "destroy", G_CALLBACK(expander_gone), e);
    return e->revealer;
}

/* A row button: icon, label, optional muted detail, a check when selected. Connect "clicked" yourself. */
GtkWidget *status_menu_row(GtkWidget *box, const char *icon, const char *label, const char *detail, gboolean checked) {
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    status_style(button, "fg-qs-row");
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_container_add(GTK_CONTAINER(button), line);
    if (icon) gtk_box_pack_start(GTK_BOX(line), image_new(icon, 16), FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(line), text, TRUE, TRUE, 0);
    GtkWidget *name = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(name), 1); /* fill the width given, never widen the panel */
    gtk_box_pack_start(GTK_BOX(text), name, FALSE, FALSE, 0);
    if (detail && *detail) {
        GtkWidget *more = gtk_label_new(detail);
        gtk_label_set_xalign(GTK_LABEL(more), 0);
        gtk_label_set_ellipsize(GTK_LABEL(more), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(more), 1); /* fill the width given, never widen the panel */
        status_style(more, "fg-qs-detail");
        gtk_box_pack_start(GTK_BOX(text), more, FALSE, FALSE, 0);
    }
    if (checked) {
        GtkWidget *check = image_new("object-select-symbolic", 14);
        status_style(check, "fg-qs-check");
        gtk_box_pack_end(GTK_BOX(line), check, FALSE, FALSE, 0);
        status_style(button, "selected");
    }
    g_autofree char *accessible = detail && *detail ? g_strdup_printf("%s, %s", label, detail) : g_strdup(label);
    atk_object_set_name(gtk_widget_get_accessible(button), accessible);
    g_object_set_data(G_OBJECT(button), "fg-line", line);
    gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);
    return button;
}

GtkWidget *status_menu_heading(GtkWidget *box, const char *text) {
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    status_style(label, "fg-qs-heading");
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    return label;
}

GtkWidget *status_menu_info(GtkWidget *box, const char *label, const char *value) {
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    status_style(line, "fg-qs-info");
    GtkWidget *name = gtk_label_new(label);
    status_style(name, "fg-qs-detail");
    gtk_box_pack_start(GTK_BOX(line), name, FALSE, FALSE, 0);
    GtkWidget *text = gtk_label_new(value);
    gtk_label_set_selectable(GTK_LABEL(text), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(text), 1); /* fill the width given, never widen the panel */
    gtk_label_set_xalign(GTK_LABEL(text), 1);
    gtk_widget_set_can_focus(text, FALSE);
    gtk_box_pack_end(GTK_BOX(line), text, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    return line;
}

void status_menu_separator(GtkWidget *box) {
    GtkWidget *line = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    status_style(line, "fg-qs-separator");
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
}

static void open_settings_page(GtkButton *button, gpointer data) {
    (void)button;
    g_autofree char *command = data ? g_strdup_printf("stillo-settings --page %s", (char *)data)
                                    : g_strdup("stillo-settings");
    status_close();
    status_run(command);
}

void status_menu_settings(GtkWidget *box, const char *label, const char *page) {
    status_menu_separator(box);
    GtkWidget *row = status_menu_row(box, NULL, label, NULL, FALSE);
    status_style(row, "fg-qs-link");
    g_signal_connect(row, "clicked", G_CALLBACK(open_settings_page), (gpointer)page);
}

/* ---- Layout of the pills ---- */

static void pill_main_clicked(GtkButton *button, gpointer data) {
    (void)button;
    Pill *pill = data;
    if (pill->toggle) pill->toggle(pill);
    else if (pill->expander) open_expander(pill->expander);
}

static void pill_widgets_gone(GtkWidget *widget, gpointer data) {
    (void)widget;
    Pill *pill = data;
    pill->root = pill->main = pill->arrow = pill->image = pill->title_label = pill->subtitle_label = NULL;
    pill->expander = NULL;
}

static GtkWidget *pill_build(Pill *pill) {
    pill->root = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    status_style(pill->root, "fg-qs-toggle");
    gtk_widget_set_hexpand(pill->root, TRUE);
    pill->main = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(pill->main), GTK_RELIEF_NONE);
    status_style(pill->main, "fg-qs-toggle-main");
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_container_add(GTK_CONTAINER(pill->main), line);
    pill->image = image_new("emblem-system-symbolic", 16);
    gtk_box_pack_start(GTK_BOX(line), pill->image, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(line), text, TRUE, TRUE, 0);
    pill->title_label = gtk_label_new(NULL);
    status_style(pill->title_label, "fg-qs-toggle-title");
    gtk_label_set_xalign(GTK_LABEL(pill->title_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(pill->title_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(pill->title_label), 1); /* fill the width given, never widen the panel */
    gtk_box_pack_start(GTK_BOX(text), pill->title_label, FALSE, FALSE, 0);
    pill->subtitle_label = gtk_label_new(NULL);
    status_style(pill->subtitle_label, "fg-qs-toggle-subtitle");
    gtk_label_set_xalign(GTK_LABEL(pill->subtitle_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(pill->subtitle_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(pill->subtitle_label), 1); /* fill the width given, never widen the panel */
    gtk_widget_set_no_show_all(pill->subtitle_label, TRUE);
    gtk_box_pack_start(GTK_BOX(text), pill->subtitle_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(pill->root), pill->main, TRUE, TRUE, 0);
    g_signal_connect(pill->main, "clicked", G_CALLBACK(pill_main_clicked), pill);
    if (pill->menu) {
        pill->expander = status_expander_new(pill->title, pill->icon, pill->menu, pill);
        status_style(pill->root, "has-menu");
        pill->arrow = status_expander_arrow(pill->expander);
        gtk_box_pack_end(GTK_BOX(pill->root), pill->arrow, FALSE, FALSE, 0);
    }
    g_signal_connect(pill->root, "destroy", G_CALLBACK(pill_widgets_gone), pill);
    draw_pill(pill);
    return pill->root;
}

static void relayout(void) {
    if (!grid) return;
    if (current) {
        /* Find out whether the open menu belongs to a pill, so it can stay open in the new layout. */
        for (guint i = 0; i < pills->len; i++) {
            Pill *pill = g_ptr_array_index(pills, i);
            if (pill->expander == current) {
                g_free(reopen);
                reopen = g_strdup(pill->id);
                current = NULL;
            }
        }
    }
    for (guint i = 0; i < pills->len; i++) {
        Pill *pill = g_ptr_array_index(pills, i);
        if (pill->expander) g_ptr_array_remove(expanders, pill->expander);
    }
    gtk_container_foreach(GTK_CONTAINER(grid), destroy_child, NULL);
    GtkWidget *row = NULL;
    Pill *pair[2] = {NULL, NULL};
    int in_row = 0, rows = 0;
    Expander *restore = NULL;
    for (guint i = 0; i <= pills->len; i++) {
        Pill *pill = i < pills->len ? g_ptr_array_index(pills, i) : NULL;
        if (pill && !pill->shown) continue;
        if (pill) {
            if (!row) {
                row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
                gtk_box_set_homogeneous(GTK_BOX(row), TRUE);
                status_style(row, "fg-qs-row-of-pills");
                if (!rows++) status_style(row, "first");
                gtk_box_pack_start(GTK_BOX(grid), row, FALSE, FALSE, 0);
            }
            gtk_box_pack_start(GTK_BOX(row), pill_build(pill), TRUE, TRUE, 0);
            pair[in_row++] = pill;
        }
        if ((in_row == 2 || !pill) && row) {
            if (in_row == 1) gtk_box_pack_start(GTK_BOX(row), gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0), TRUE, TRUE, 0);
            for (int k = 0; k < in_row; k++)
                if (pair[k]->expander) {
                    gtk_box_pack_start(GTK_BOX(grid), status_expander_revealer(pair[k]->expander), FALSE, FALSE, 0);
                    if (reopen && g_str_equal(reopen, pair[k]->id)) restore = pair[k]->expander;
                }
            row = NULL;
            in_row = 0; /* a lone last pill keeps half the width, beside an empty slot */
        }
    }
    gtk_widget_show_all(grid);
    if (restore) {
        current = restore;
        set_open(restore, TRUE, FALSE);
    }
    g_clear_pointer(&reopen, g_free);
}

/* ---- The bar's status pill ---- */

static char *battery_icon_name, *battery_text;
static gboolean battery_present;

static void sync_bars(void) {
    for (guint i = 0; bars && i < bars->len; i++) {
        GtkWidget *button = g_ptr_array_index(bars, i);
        struct { const char *key, *icon; } slots[] = {
            {"fg-net", status_network_icon()},
            {"fg-vpn", status_network_vpn() ? "network-vpn-symbolic" : NULL},
            {"fg-bt", status_bluetooth_icon()},
            {"fg-sound", status_sound_icon()},
            {"fg-battery", battery_present ? battery_icon_name : NULL},
        };
        for (size_t s = 0; s < G_N_ELEMENTS(slots); s++) {
            GtkWidget *image = g_object_get_data(G_OBJECT(button), slots[s].key);
            if (slots[s].icon) gtk_image_set_from_icon_name(GTK_IMAGE(image), slots[s].icon, GTK_ICON_SIZE_BUTTON);
            gtk_widget_set_visible(image, slots[s].icon != NULL);
        }
        GtkWidget *percent = g_object_get_data(G_OBJECT(button), "fg-percent");
        gtk_label_set_text(GTK_LABEL(percent), battery_text ? battery_text : "");
        gtk_widget_set_visible(percent, battery_present && battery_text);
    }
}

static gboolean changed_now(gpointer data) {
    (void)data;
    changed_source = 0;
    gboolean layout = FALSE;
    for (guint i = 0; i < pills->len; i++) {
        Pill *pill = g_ptr_array_index(pills, i);
        gboolean was = pill->shown && pill->root != NULL;
        if (pill->sync) pill->sync(pill);
        if (window && (pill->shown != was || (pill->shown && !pill->root))) layout = TRUE;
    }
    sync_bars();
    if (!window) return G_SOURCE_REMOVE;
    if (layout) relayout();
    else for (guint i = 0; i < pills->len; i++) draw_pill(g_ptr_array_index(pills, i));
    sync_open();
    return G_SOURCE_REMOVE;
}

void status_changed(void) {
    if (!changed_source) changed_source = g_idle_add(changed_now, NULL);
}

/* ---- Built-in: battery, power mode and brightness ---- */

static GPtrArray *profiles;      /* char *, as power-profiles-daemon lists them */
static char *profile, *profile_service, *profile_path;
static double battery_percent;
static guint32 battery_state;
static gint64 battery_seconds;
static Pill power_pill = {.id = "power-mode"};

static const char *profile_label(const char *id) {
    if (g_strcmp0(id, "performance") == 0) return "Performance";
    if (g_strcmp0(id, "power-saver") == 0) return "Power Saver";
    return "Balanced";
}

static const char *profile_icon(const char *id) {
    if (g_strcmp0(id, "performance") == 0) return "power-profile-performance-symbolic";
    if (g_strcmp0(id, "power-saver") == 0) return "power-profile-power-saver-symbolic";
    return "power-profile-balanced-symbolic";
}

static void read_battery(GVariant *props) {
    gboolean present = FALSE;
    guint32 kind = 0;
    g_variant_lookup(props, "IsPresent", "b", &present);
    g_variant_lookup(props, "Type", "u", &kind);
    g_variant_lookup(props, "Percentage", "d", &battery_percent);
    g_variant_lookup(props, "State", "u", &battery_state);
    gint64 empty = 0, full = 0;
    g_variant_lookup(props, "TimeToEmpty", "x", &empty);
    g_variant_lookup(props, "TimeToFull", "x", &full);
    battery_seconds = battery_state == 1 ? full : empty;
    battery_present = present && kind == 2; /* 2: a battery, not a UPS or the line */
    g_free(battery_icon_name);
    const char *icon = NULL;
    if (g_variant_lookup(props, "IconName", "&s", &icon) && *icon) battery_icon_name = g_strdup(icon);
    else battery_icon_name = g_strdup_printf("battery-level-%d%s-symbolic", (int)(battery_percent / 10) * 10,
                                             battery_state == 1 ? "-charging" : "");
    g_free(battery_text);
    battery_text = g_strdup_printf("%.0f%%", battery_percent);
}

static void battery_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    GVariant *props = g_variant_get_child_value(reply, 0);
    read_battery(props);
    g_variant_unref(props);
    g_variant_unref(reply);
    status_changed();
}

static void fetch_battery(void) {
    g_dbus_connection_call(system_bus, UPOWER, DISPLAY_DEVICE, "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.freedesktop.UPower.Device"), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, battery_ready, NULL);
}

static void profiles_ready(GObject *source, GAsyncResult *result, gpointer data) {
    const char *service = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) {
        /* Older daemons use the hadess name. */
        if (g_str_equal(service, "org.freedesktop.UPower.PowerProfiles"))
            g_dbus_connection_call(system_bus, "net.hadess.PowerProfiles", "/net/hadess/PowerProfiles",
                "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", "net.hadess.PowerProfiles"),
                G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, profiles_ready,
                (gpointer) "net.hadess.PowerProfiles");
        return;
    }
    g_free(profile_service);
    profile_service = g_strdup(service);
    g_free(profile_path);
    profile_path = g_str_equal(service, "net.hadess.PowerProfiles") ? g_strdup("/net/hadess/PowerProfiles")
                                                                    : g_strdup("/org/freedesktop/UPower/PowerProfiles");
    GVariant *props = g_variant_get_child_value(reply, 0);
    g_clear_pointer(&profile, g_free);
    g_variant_lookup(props, "ActiveProfile", "s", &profile);
    g_ptr_array_set_size(profiles, 0);
    GVariant *all = g_variant_lookup_value(props, "Profiles", G_VARIANT_TYPE("aa{sv}"));
    if (all) {
        GVariantIter it;
        GVariant *dict;
        g_variant_iter_init(&it, all);
        while ((dict = g_variant_iter_next_value(&it))) {
            char *id = NULL;
            if (g_variant_lookup(dict, "Profile", "s", &id)) g_ptr_array_add(profiles, id);
            g_variant_unref(dict);
        }
        g_variant_unref(all);
    }
    g_variant_unref(props);
    g_variant_unref(reply);
    status_changed();
}

static void fetch_profiles(void) {
    g_dbus_connection_call(system_bus, "org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles",
        "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", "org.freedesktop.UPower.PowerProfiles"),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, profiles_ready,
        (gpointer) "org.freedesktop.UPower.PowerProfiles");
}

static void system_props_changed(GDBusConnection *connection, const char *sender, const char *path,
                                 const char *iface, const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)iface; (void)signal; (void)params; (void)data;
    if (g_str_equal(path, DISPLAY_DEVICE)) fetch_battery();
    else fetch_profiles();
}

static void power_sync(Pill *pill) {
    gboolean shown = profile_service && profiles->len > 0;
    status_pill_set(pill, profile_icon(profile), "Power Mode", profile_label(profile),
                    profile && !g_str_equal(profile, "balanced"), shown);
}

static char *profile_error;   /* why the last switch failed, shown in the menu until the next one */

static void profile_set(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    g_clear_pointer(&profile_error, g_free);
    if (!reply) {
        g_dbus_error_strip_remote_error(error);
        profile_error = g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED)
            ? g_strdup("The system did not allow this session to change the power mode.")
            : g_strdup_printf("Could not change the power mode: %s", error->message);
        g_warning("Power mode: %s", error->message);
    }
    fetch_profiles();   /* show what the daemon really has, not what we asked for */
}

static void choose_profile(GtkButton *button, gpointer data) {
    (void)button;
    if (!profile_service) return;
    g_dbus_connection_call(system_bus, profile_service, profile_path, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", profile_service, "ActiveProfile", g_variant_new_string(data)), NULL,
        G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 25000, NULL, profile_set, NULL);
    g_free(profile);
    profile = g_strdup(data);
    status_changed();
}

static void menu_note(GtkWidget *box, const char *text) {
    GtkWidget *note = gtk_label_new(text);
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(note), 40);
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    status_style(note, "fg-qs-detail");
    status_style(note, "fg-qs-note");
    gtk_box_pack_start(GTK_BOX(box), note, FALSE, FALSE, 0);
}

static char *duration(gint64 seconds) {
    int minutes = (int)(seconds / 60);
    if (minutes < 60) return g_strdup_printf("%d min", minutes);
    return g_strdup_printf("%d h %02d min", minutes / 60, minutes % 60);
}

static void power_menu(GtkWidget *box, gpointer data) {
    (void)data;
    static const char *order[] = {"performance", "balanced", "power-saver"};
    static const char *detail[] = {"Faster, uses more energy", "Standard performance and energy use",
                                   "Slower, saves battery"};
    for (size_t i = 0; i < G_N_ELEMENTS(order); i++) {
        gboolean offered = FALSE;
        for (guint p = 0; p < profiles->len; p++) offered |= g_str_equal(g_ptr_array_index(profiles, p), order[i]);
        if (!offered) {
            /* power-profiles-daemon offers Performance only with a CPU or platform driver that has one. */
            if (i == 0) {
                GtkWidget *row = status_menu_row(box, profile_icon(order[i]), profile_label(order[i]),
                                                 "Not supported by this computer's drivers", FALSE);
                gtk_widget_set_sensitive(row, FALSE);
                gtk_widget_set_tooltip_text(row, "This machine has no CPU or firmware power profile driver "
                                                 "(common in virtual machines), so only Balanced and Power Saver "
                                                 "are available.");
            }
            continue;
        }
        GtkWidget *row = status_menu_row(box, profile_icon(order[i]), profile_label(order[i]), detail[i],
                                         g_strcmp0(profile, order[i]) == 0);
        g_signal_connect(row, "clicked", G_CALLBACK(choose_profile), (gpointer)order[i]);
    }
    if (profile_error) menu_note(box, profile_error);
    if (battery_present) {
        status_menu_separator(box);
        g_autofree char *level = g_strdup_printf("%.0f%%", battery_percent);
        status_menu_info(box, "Battery", level);
        const char *state = battery_state == 1 ? "Charging" : battery_state == 2 ? "On battery"
                          : battery_state == 4 ? "Fully charged" : "Plugged in";
        status_menu_info(box, "State", state);
        if (battery_seconds > 0) {
            g_autofree char *left = duration(battery_seconds);
            status_menu_info(box, battery_state == 1 ? "Until full" : "Remaining", left);
        }
    }
    status_menu_settings(box, "Power Settings", "power");
}

/* Brightness of the first backlight, set through logind so no root helper is needed. */
static char *backlight;
static int brightness_max;

static int read_int(const char *dir, const char *file) {
    g_autofree char *path = g_build_filename("/sys/class/backlight", dir, file, NULL);
    g_autofree char *text = NULL;
    return g_file_get_contents(path, &text, NULL, NULL) ? atoi(text) : -1;
}

static void find_backlight(void) {
    GDir *dir = g_dir_open("/sys/class/backlight", 0, NULL);
    const char *name;
    while (dir && (name = g_dir_read_name(dir))) {
        int max = read_int(name, "max_brightness");
        if (max > 0) {
            backlight = g_strdup(name);
            brightness_max = max;
            break;
        }
    }
    if (dir) g_dir_close(dir);
}

static guint brightness_source;
static int brightness_wanted;

static gboolean apply_brightness(gpointer data) {
    (void)data;
    brightness_source = 0;
    g_dbus_connection_call(system_bus, "org.freedesktop.login1", "/org/freedesktop/login1/session/auto",
        "org.freedesktop.login1.Session", "SetBrightness",
        g_variant_new("(ssu)", "backlight", backlight, (guint32)brightness_wanted), NULL,
        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
    return G_SOURCE_REMOVE;
}

static void brightness_moved(GtkRange *range, gpointer data) {
    (void)data;
    brightness_wanted = MAX(1, (int)lround(gtk_range_get_value(range) / 100.0 * brightness_max));
    if (!brightness_source) brightness_source = g_timeout_add(60, apply_brightness, NULL);
}

GtkWidget *slider_new(const char *icon, const char *name, double value) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_range_set_value(GTK_RANGE(scale), value);
    gtk_widget_set_hexpand(scale, TRUE);
    status_style(scale, "fg-qs-slider");
    atk_object_set_name(gtk_widget_get_accessible(scale), name);
    (void)icon;
    return scale;
}

static GtkWidget *brightness_row(void) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    status_style(row, "fg-qs-slider-row");
    GtkWidget *icon = image_new("display-brightness-symbolic", 16);
    status_style(icon, "fg-qs-slider-icon");
    gtk_box_pack_start(GTK_BOX(row), icon, FALSE, FALSE, 0);
    int now = read_int(backlight, "brightness");
    GtkWidget *scale = slider_new(NULL, "Brightness", now < 0 ? 100 : 100.0 * now / brightness_max);
    gtk_range_set_range(GTK_RANGE(scale), 1, 100);
    g_signal_connect(scale, "value-changed", G_CALLBACK(brightness_moved), NULL);
    gtk_box_pack_start(GTK_BOX(row), scale, TRUE, TRUE, 0);
    return row;
}

/* ---- Built-in: Night Light, dark style, Do Not Disturb ---- */

static GSettings *desktop_settings, *interface_settings;
static gboolean dnd_paused, dnd_service;
static Pill night_pill = {.id = "night-light"}, dark_pill = {.id = "dark-style"}, dnd_pill = {.id = "dnd"};

static void night_sync(Pill *pill) {
    gboolean on = desktop_settings && g_settings_get_boolean(desktop_settings, "night-light-enabled");
    const char *subtitle = !on ? "Off" : fg_night_light_supported() ? "On" : "Not available here";
    status_pill_set(pill, "night-light-symbolic", "Night Light", subtitle, on, desktop_settings != NULL);
}

static void night_toggle(Pill *pill) {
    (void)pill;
    g_settings_set_boolean(desktop_settings, "night-light-enabled",
                           !g_settings_get_boolean(desktop_settings, "night-light-enabled"));
}

static void warmth_moved(GtkRange *range, gpointer data) {
    (void)data;
    /* The slider runs from cool on the left to warm on the right, like GNOME's. */
    int kelvin = 6500 - (int)gtk_range_get_value(range);
    g_settings_set_int(desktop_settings, "night-light-temperature", kelvin);
    if (!g_settings_get_boolean(desktop_settings, "night-light-enabled"))
        g_settings_set_boolean(desktop_settings, "night-light-enabled", TRUE);
}

static void night_menu(GtkWidget *box, gpointer data) {
    (void)data;
    status_menu_heading(box, "Color temperature");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    status_style(row, "fg-qs-menu-slider");
    gtk_box_pack_start(GTK_BOX(row), image_new("weather-clear-symbolic", 14), FALSE, FALSE, 0);
    GtkWidget *scale = slider_new(NULL, "Night Light warmth", 0);
    gtk_range_set_range(GTK_RANGE(scale), 0, 6500 - 1700);
    gtk_range_set_value(GTK_RANGE(scale), 6500 - g_settings_get_int(desktop_settings, "night-light-temperature"));
    g_signal_connect(scale, "value-changed", G_CALLBACK(warmth_moved), NULL);
    gtk_box_pack_start(GTK_BOX(row), scale, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), image_new("night-light-symbolic", 14), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    if (!fg_night_light_supported() && g_settings_get_boolean(desktop_settings, "night-light-enabled")) {
        menu_note(box, "This display's driver has no color table, so its colors stay as they are.");
    }
    status_menu_settings(box, "Display Settings", "displays");
}

static gboolean dark_now(void) {
    if (!interface_settings) return FALSE;
    g_autofree char *scheme = g_settings_get_string(interface_settings, "color-scheme");
    return !g_str_equal(scheme, "prefer-light");
}

static void dark_sync(Pill *pill) {
    gboolean dark = dark_now();
    const char *icon = gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), "stillo-dark-style-symbolic")
                     ? "stillo-dark-style-symbolic" : "weather-clear-night-symbolic";
    status_pill_set(pill, icon, "Dark Style", dark ? "On" : "Off", dark, interface_settings != NULL);
}

static void dark_toggle(Pill *pill) {
    (void)pill;
    g_settings_set_string(interface_settings, "color-scheme", dark_now() ? "prefer-light" : "prefer-dark");
}

static void dnd_sync(Pill *pill) {
    status_pill_set(pill, dnd_paused ? "notifications-disabled-symbolic" : "preferences-system-notifications-symbolic",
                    "Do Not Disturb", dnd_paused ? "Pop-ups wait" : "Off", dnd_paused, dnd_service);
}

static void dnd_toggle(Pill *pill) {
    (void)pill;
    dnd_paused = !dnd_paused;
    g_dbus_connection_call(session_bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", DUNST_CMD, "paused", g_variant_new_boolean(dnd_paused)), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL, NULL);
    status_changed();
}

static void dnd_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    dnd_service = reply != NULL;
    if (reply) {
        GVariant *value;
        g_variant_get(reply, "(v)", &value);
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) dnd_paused = g_variant_get_boolean(value);
        g_variant_unref(value);
        g_variant_unref(reply);
    }
    status_changed();
}

static void fetch_dnd(void) {
    g_dbus_connection_call(session_bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", DUNST_CMD, "paused"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000,
        NULL, dnd_ready, NULL);
}

static void dunst_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    fetch_dnd();
}

static void settings_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    status_changed();
}

/* ---- Plugin pills ---- */

static GPtrArray *plugin_pills; /* Pill, one per plugin item, rebuilt when the plugins change */

static void plugin_sync(Pill *pill) {
    FgQuickItem *item = pill->data;
    const char *subtitle = item->subtitle ? item->subtitle : item->active ? "On" : "Off";
    status_pill_set(pill, *item->icon ? item->icon : "application-x-addon-symbolic", item->label, subtitle,
                    item->active, TRUE);
}

static void plugin_toggle(Pill *pill) {
    FgQuickItem *item = pill->data;
    fg_quick_settings_set_active(item, !item->active);
    status_changed();
}

static void plugin_entry(GtkButton *button, gpointer data) {
    (void)button;
    Pill *pill = data;
    fg_quick_settings_activate_entry(pill->data, g_object_get_data(G_OBJECT(button), "fg-entry"));
}

static void plugin_menu(GtkWidget *box, gpointer data) {
    Pill *pill = data;
    FgQuickItem *item = pill->data;
    for (guint i = 0; item->entries && i < item->entries->len; i++) {
        FgQuickEntry *entry = g_ptr_array_index(item->entries, i);
        GtkWidget *row = status_menu_row(box, *entry->icon ? entry->icon : NULL, entry->label, NULL, entry->checked);
        g_object_set_data_full(G_OBJECT(row), "fg-entry", g_strdup(entry->id), g_free);
        g_signal_connect(row, "clicked", G_CALLBACK(plugin_entry), pill);
    }
    status_menu_settings(box, "Plugin Settings", "plugins");
}

static void pill_free(gpointer data) {
    Pill *pill = data;
    g_ptr_array_remove(pills, pill);
    if (pill->root) gtk_widget_destroy(pill->root);
    g_free(pill->icon); g_free(pill->title); g_free(pill->subtitle); g_free((char *)pill->id);
    g_free(pill);
}

static void plugins_changed(void) {
    /* Items are replaced wholesale on each answer, so the pills are rebuilt with them. */
    g_free(reopen);
    reopen = NULL;
    for (guint i = 0; current && i < plugin_pills->len; i++) {
        Pill *pill = g_ptr_array_index(plugin_pills, i);
        if (pill->expander == current) {
            reopen = g_strdup(pill->id);
            current = NULL;
        }
        if (pill->expander) g_ptr_array_remove(expanders, pill->expander);
    }
    g_ptr_array_set_size(plugin_pills, 0);
    GPtrArray *items = fg_quick_settings_items();
    for (guint i = 0; items && i < items->len; i++) {
        FgQuickItem *item = g_ptr_array_index(items, i);
        Pill *pill = g_new0(Pill, 1);
        pill->id = g_strdup_printf("plugin:%s/%s", item->provider, item->id);
        pill->sync = plugin_sync;
        /* An item with a submenu opens it on click, like Power Mode; a plain item switches. */
        pill->menu = item->entries && item->entries->len ? plugin_menu : NULL;
        pill->toggle = pill->menu ? NULL : plugin_toggle;
        pill->data = item;
        plugin_sync(pill);
        g_ptr_array_add(pills, pill);
        g_ptr_array_add(plugin_pills, pill);
    }
    char *keep = reopen;
    reopen = NULL;
    relayout();
    reopen = keep;
    if (reopen && window) {
        for (guint i = 0; i < plugin_pills->len; i++) {
            Pill *pill = g_ptr_array_index(plugin_pills, i);
            if (pill->expander && g_str_equal(pill->id, reopen)) {
                current = pill->expander;
                set_open(current, TRUE, FALSE);
            }
        }
    }
    g_clear_pointer(&reopen, g_free);
    status_changed();
}

/* ---- Header: battery, screenshot, settings, lock, power ---- */

static void screenshot_notify(const char *icon, const char *summary, const char *body) {
    g_dbus_connection_call(session_bus, DUNST, DUNST_PATH, "org.freedesktop.Notifications", "Notify",
        g_variant_new("(susss@as@a{sv}i)", "Screenshot", 0u, icon, summary, body,
                      g_variant_new_strv(NULL, 0), g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0), 4000),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
}

static void screenshot_saved(GFile *file) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *stamp = g_date_time_format(now, "Screenshot from %Y-%m-%d %H-%M-%S.png");
    const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    g_autofree char *dir = pictures ? g_build_filename(pictures, "Screenshots", NULL)
                                  : g_build_filename(g_get_home_dir(), "Pictures", "Screenshots", NULL);
    g_mkdir_with_parents(dir, 0755);
    g_autofree char *target_path = g_build_filename(dir, stamp, NULL);
    g_autoptr(GFile) target = g_file_new_for_path(target_path);
    GError *error = NULL;
    if (!g_file_move(file, target, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &error)) {
        g_clear_error(&error);
        if (!g_file_copy(file, target, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &error)) {
            g_warning("Screenshot: %s", error->message);
            g_error_free(error);
            return;
        }
    }
    g_autofree char *body = g_strdup_printf("Saved to %s", target_path);
    screenshot_notify(target_path, "Screenshot taken", body);
}

/* Without a working portal, wlroots compositors can still be captured with grim (wlr-screencopy). */
static void screenshot_fallback(void) {
    g_autofree char *grim = g_find_program_in_path("grim");
    g_autofree char *temp = g_build_filename(g_get_user_runtime_dir(), "stillo-screenshot.png", NULL);
    char *argv[] = { grim, temp, NULL };
    int status = -1;
    if (grim && g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                             NULL, NULL, NULL, NULL, &status, NULL) && status == 0) {
        g_autoptr(GFile) file = g_file_new_for_path(temp);
        screenshot_saved(file);
        return;
    }
    screenshot_notify("dialog-error-symbolic", "Screenshot failed",
                      "The screenshot portal is not available and grim is not installed.");
}

static void portal_response(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                            const char *signal, GVariant *params, gpointer data) {
    (void)sender; (void)path; (void)iface; (void)signal;
    g_dbus_connection_signal_unsubscribe(connection, *(guint *)data);
    guint32 response = 2;
    GVariant *results = NULL;
    g_variant_get(params, "(u@a{sv})", &response, &results);
    const char *uri = NULL;
    if (response == 0 && g_variant_lookup(results, "uri", "&s", &uri)) {
        g_autoptr(GFile) file = g_file_new_for_uri(uri);
        screenshot_saved(file);
    } else if (response == 2) {
        screenshot_fallback();   /* 1 means the user cancelled */
    }
    g_variant_unref(results);
}

static void portal_called(GObject *source, GAsyncResult *result, gpointer data) {
    guint *subscription = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) return;
    g_dbus_connection_signal_unsubscribe(G_DBUS_CONNECTION(source), *subscription);
    screenshot_fallback();
}

static gboolean take_screenshot(gpointer data);

/* Stillo Screenshot opens its capture bar; the portal and grim remain for a build without it. */
static gboolean open_capture_bar(gpointer data) {
    (void)data;
    char *argv[] = {"stillo-screenshot", "--ui", NULL};
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL))
        take_screenshot(NULL);
    return G_SOURCE_REMOVE;
}

static gboolean take_screenshot(gpointer data) {
    (void)data;
    if (x11) {
        GdkWindow *root = gdk_get_default_root_window();
        GdkPixbuf *shot = gdk_pixbuf_get_from_window(root, 0, 0, gdk_window_get_width(root),
                                                     gdk_window_get_height(root));
        if (!shot) return G_SOURCE_REMOVE;
        g_autofree char *temp = g_build_filename(g_get_user_runtime_dir(), "stillo-screenshot.png", NULL);
        if (gdk_pixbuf_save(shot, temp, "png", NULL, NULL)) {
            g_autoptr(GFile) file = g_file_new_for_path(temp);
            screenshot_saved(file);
        }
        g_object_unref(shot);
        return G_SOURCE_REMOVE;
    }
    /* Wayland: xdg-desktop-portal-wlr captures the outputs over wlr-screencopy. */
    g_autofree char *token = g_strdup_printf("stillo%u", g_random_int());
    g_autofree char *sender = g_strdup(g_dbus_connection_get_unique_name(session_bus) + 1);
    g_strdelimit(sender, ".", '_');
    g_autofree char *request = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&options, "{sv}", "interactive", g_variant_new_boolean(FALSE));
    guint *subscription = g_new0(guint, 1);
    *subscription = g_dbus_connection_signal_subscribe(session_bus, "org.freedesktop.portal.Desktop",
        "org.freedesktop.portal.Request", "Response", request, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        portal_response, subscription, g_free);
    g_dbus_connection_call(session_bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Screenshot", "Screenshot", g_variant_new("(sa{sv})", "", &options), NULL,
        G_DBUS_CALL_FLAGS_NONE, 30000, NULL, portal_called, subscription);
    return G_SOURCE_REMOVE;
}

static void screenshot_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    status_close();
    /* Let the panel slide away before the capture. */
    g_timeout_add(400, open_capture_bar, NULL);
}

static void settings_clicked(GtkButton *button, gpointer data) {
    open_settings_page(button, data);
}

static void lock_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    status_close();
    fg_session_lock();
}

static void session_row(GtkButton *button, gpointer data) {
    (void)button;
    int action = GPOINTER_TO_INT(data);
    status_close();
    if (action < 0) {
        g_dbus_connection_call(system_bus, "org.freedesktop.login1", "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager", "Suspend", g_variant_new("(b)", TRUE), NULL,
            G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, NULL, NULL);
        return;
    }
    fg_session_request((FgSessionAction)action);
}

static void session_menu(GtkWidget *box, gpointer data) {
    (void)data;
    struct { const char *icon, *label; int action; } rows[] = {
        {"media-playback-pause-symbolic", "Suspend", -1},
        {"system-reboot-symbolic", "Restart…", FG_SESSION_RESTART},
        {"view-refresh-symbolic", "Restart and Restore Apps…", FG_SESSION_RESTORE},
        {"system-shutdown-symbolic", "Power Off…", FG_SESSION_POWER_OFF},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(rows); i++) {
        GtkWidget *row = status_menu_row(box, rows[i].icon, rows[i].label, NULL, FALSE);
        g_signal_connect(row, "clicked", G_CALLBACK(session_row), GINT_TO_POINTER(rows[i].action));
    }
    status_menu_separator(box);
    GtkWidget *row = status_menu_row(box, "system-log-out-symbolic", "Log Out…", NULL, FALSE);
    g_signal_connect(row, "clicked", G_CALLBACK(session_row), GINT_TO_POINTER(FG_SESSION_LOG_OUT));
}

static GtkWidget *round_button(const char *icon, const char *name) {
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_container_add(GTK_CONTAINER(button), image_new(icon, 16));
    status_style(button, "fg-qs-round");
    gtk_widget_set_tooltip_text(button, name);
    atk_object_set_name(gtk_widget_get_accessible(button), name);
    return button;
}

static GtkWidget *header(void) {
    GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    status_style(row, "fg-qs-header");
    gtk_box_pack_start(GTK_BOX(wrap), row, FALSE, FALSE, 0);
    if (battery_present) {
        GtkWidget *chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        status_style(chip, "fg-qs-chip");
        gtk_box_pack_start(GTK_BOX(chip), image_new(battery_icon_name, 16), FALSE, FALSE, 0);
        g_autofree char *text = NULL;
        if (battery_seconds > 0 && battery_state != 4) {
            g_autofree char *left = duration(battery_seconds);
            text = g_strdup_printf("%.0f%%  ·  %s", battery_percent, left);
        } else text = g_strdup_printf("%.0f%%", battery_percent);
        gtk_box_pack_start(GTK_BOX(chip), gtk_label_new(text), FALSE, FALSE, 0);
        gtk_widget_set_valign(chip, GTK_ALIGN_CENTER);
        g_autofree char *name = g_strdup_printf("Battery %s", text);
        atk_object_set_name(gtk_widget_get_accessible(chip), name);
        gtk_box_pack_start(GTK_BOX(row), chip, FALSE, FALSE, 0);
    } else {
        GtkWidget *title = gtk_label_new("Quick Settings");
        status_style(title, "fg-qs-title");
        gtk_box_pack_start(GTK_BOX(row), title, FALSE, FALSE, 0);
    }
    Expander *power = status_expander_new("Power Off or Log Out", "system-shutdown-symbolic", session_menu, NULL);
    GtkWidget *power_button = status_expander_arrow(power);
    gtk_container_foreach(GTK_CONTAINER(power_button), destroy_child, NULL);
    gtk_container_add(GTK_CONTAINER(power_button), image_new("system-shutdown-symbolic", 16));
    unstyle(power_button, "fg-qs-arrow");
    status_style(power_button, "fg-qs-round");
    gtk_widget_set_tooltip_text(power_button, "Power off, restart or log out");
    atk_object_set_name(gtk_widget_get_accessible(power_button), "Power off, restart or log out");
    gtk_box_pack_end(GTK_BOX(row), power_button, FALSE, FALSE, 0);
    GtkWidget *lock = round_button("system-lock-screen-symbolic", "Lock screen");
    g_signal_connect(lock, "clicked", G_CALLBACK(lock_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(row), lock, FALSE, FALSE, 0);
    GtkWidget *settings = round_button("emblem-system-symbolic", "Settings");
    g_signal_connect(settings, "clicked", G_CALLBACK(settings_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(row), settings, FALSE, FALSE, 0);
    GtkWidget *shot = round_button("camera-photo-symbolic", "Screenshot or screen recording");
    g_signal_connect(shot, "clicked", G_CALLBACK(screenshot_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(row), shot, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(wrap), status_expander_revealer(power), FALSE, FALSE, 0);
    return wrap;
}

/* ---- The panel window and its motion (as in the notification center) ---- */

static gint64 hold_until;
static guint hold_source;

static gboolean hold_over(gpointer data) {
    (void)data;
    hold_source = 0;
    status_changed();
    return G_SOURCE_REMOVE;
}

void status_menu_hold(void) {
    hold_until = g_get_monotonic_time() + 800000;
    if (hold_source) g_source_remove(hold_source);
    hold_source = g_timeout_add(850, hold_over, NULL);
}

static void sync_open(void) {
    if (g_get_monotonic_time() < hold_until) return;
    if (current && current->content && !status_menu_typing()) fill(current);
}

static void place_face(void) {
    int offset = flat ? 0 : (int)((1.0 - visible) * 14 + 0.5);
    gtk_widget_set_margin_top(face, (flat ? 0 : 14) - offset);
    gtk_widget_set_margin_bottom(face, (flat ? 0 : SHADOW) + offset);
    gtk_widget_set_opacity(face, flat ? 1.0 : visible);
}

static gboolean motion_frame(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
    (void)widget; (void)data;
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    if (!motion_start) motion_start = now;
    double t = CLAMP((double)(now - motion_start) / motion_length, 0, 1);
    double ease = closing ? t * t * t : 1 - (1 - t) * (1 - t) * (1 - t);
    visible = from + ((closing ? 0.0 : 1.0) - from) * ease;
    place_face();
    if (t < 1) return G_SOURCE_CONTINUE;
    tick = 0;
    if (closing) gtk_widget_destroy(window);
    return G_SOURCE_REMOVE;
}

static void animate(gboolean open) {
    closing = !open;
    gboolean enabled = TRUE;
    g_object_get(gtk_widget_get_settings(window), "gtk-enable-animations", &enabled, NULL);
    from = visible;
    motion_start = 0;
    motion_length = (gint64)((open ? 240000 : 160000) * (open ? 1 - from : from));
    if (!enabled || flat || motion_length < 1000) {
        if (tick) gtk_widget_remove_tick_callback(window, tick);
        tick = 0;
        visible = open;
        place_face();
        if (!open) gtk_widget_destroy(window);
        return;
    }
    place_face();
    if (!tick) tick = gtk_widget_add_tick_callback(window, motion_frame, NULL, NULL);
}

void status_close(void) {
    if (!window || closing) return;
    g_clear_pointer(&catcher, fg_outside_catcher_free);
    if (x11) {
        gdk_seat_ungrab(gdk_display_get_default_seat(gtk_widget_get_display(window)));
        gtk_grab_remove(window);
    } else gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    animate(FALSE);
}

void fg_status_panel_close(void) {
    if (window) gtk_widget_destroy(window);
}

static void panel_destroyed(GtkWidget *widget, gpointer data) {
    (void)widget; (void)data;
    g_clear_pointer(&catcher, fg_outside_catcher_free);
    if (opener) unstyle(opener, "open");
    g_clear_object(&opener);
    window = holder = face = grid = NULL;
    current = NULL;
    g_ptr_array_set_size(expanders, 0);
    panel_monitor = NULL;
    tick = 0;
    closing = FALSE;
    visible = 0;
}

static gboolean outside_press(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)data;
    GtkAllocation box;
    gtk_widget_get_allocation(face, &box);
    int x, y;
    if (event->window == gtk_widget_get_window(widget)) {
        gtk_widget_translate_coordinates(widget, face, (int)event->x, (int)event->y, &x, &y);
    } else {
        int ox, oy;
        gdk_window_get_origin(gtk_widget_get_window(widget), &ox, &oy);
        gtk_widget_translate_coordinates(widget, face, (int)event->x_root - ox, (int)event->y_root - oy, &x, &y);
    }
    if (x >= 0 && y >= 0 && x < box.width && y < box.height) return FALSE;
    status_close();
    return TRUE;
}

static gboolean panel_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget; (void)data;
    if (event->keyval != GDK_KEY_Escape) return FALSE;
    if (current && !status_menu_typing()) {
        open_expander(current); /* Escape closes the submenu first */
        return TRUE;
    }
    if (current) return FALSE;
    status_close();
    return TRUE;
}

static void shape_flat(GtkWidget *widget, GtkAllocation *allocation, gpointer data) {
    (void)data;
    GdkWindow *gdk = gtk_widget_get_window(widget);
    if (!flat || !gdk) return;
    int w = allocation->width, h = allocation->height, radius = 18;
    cairo_region_t *region = cairo_region_create();
    for (int y = 0; y < h; y++) {
        int dy = MAX(0, radius - MIN(y + 1, h - y)), inset = 0;
        while ((radius - inset) * (radius - inset) + dy * dy > radius * radius) inset++;
        cairo_rectangle_int_t strip = {inset, y, w - 2 * inset, 1};
        cairo_region_union_rectangle(region, &strip);
    }
    gdk_window_shape_combine_region(gdk, region, 0, 0);
    cairo_region_destroy(region);
}

static gboolean grab_pointer(GtkWidget *widget, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(widget));
    if (gdk_seat_grab(seat, gtk_widget_get_window(widget), GDK_SEAT_CAPABILITY_ALL, TRUE, NULL, NULL, NULL, NULL)
        != GDK_GRAB_SUCCESS)
        g_warning("Quick settings: could not grab the pointer; Escape or the status pill closes it");
    if (!gtk_widget_has_grab(widget)) gtk_grab_add(widget);
    return FALSE;
}

/* Xorg: the popup grows downward from under the pill as submenus open, with its right edge fixed. */
static void keep_right(GtkWidget *widget, GtkAllocation *allocation, gpointer data) {
    (void)data;
    if (!x11 || !panel_monitor) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(panel_monitor, &area);
    int x, y;
    gtk_window_get_position(GTK_WINDOW(widget), &x, &y);
    int want = area.x + area.width - allocation->width - (flat ? 8 : 0);
    if (x != want) gtk_window_move(GTK_WINDOW(widget), want, y);
}

static void open_panel(GtkWidget *button, GdkMonitor *monitor) {
    GdkDisplay *display = gdk_monitor_get_display(monitor);
    GdkScreen *screen = gdk_display_get_default_screen(display);
    flat = x11 && !gdk_screen_is_composited(screen);
    fg_notification_center_close();
    panel_monitor = monitor;
    opener = g_object_ref(button);
    status_style(button, "open");
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    fetch_dnd();

    window = gtk_window_new(x11 ? GTK_WINDOW_POPUP : GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Stillo Quick Settings");
    GdkVisual *rgba = gdk_screen_get_rgba_visual(screen);
    if (rgba && !flat) gtk_widget_set_visual(window, rgba);
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(window), FALSE);
    gtk_widget_set_app_paintable(window, TRUE);
    status_style(window, "fg-surface");
    status_style(window, "fg-qs-window");
    if (flat) status_style(window, "fg-qs-flat");
    gboolean dark;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &dark, NULL);
    if (!dark) status_style(window, "fg-light");
    if (!x11) {
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-quick-settings");
        gtk_layer_set_monitor(GTK_WINDOW(window), monitor);
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; edge++)
            gtk_layer_set_anchor(GTK_WINDOW(window), edge, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), 0);
    }
    gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(window, "button-press-event", G_CALLBACK(outside_press), NULL);
    g_signal_connect(window, "key-press-event", G_CALLBACK(panel_key), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(panel_destroyed), NULL);

    holder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_halign(holder, GTK_ALIGN_END);
    gtk_widget_set_valign(holder, GTK_ALIGN_START);
    gtk_container_add(GTK_CONTAINER(window), holder);
    face = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    status_style(face, "fg-qs");
    gtk_widget_set_size_request(face, WIDTH, -1);
    if (!flat) {
        gtk_widget_set_margin_start(face, SHADOW);
        gtk_widget_set_margin_end(face, x11 ? SHADOW : 8);
    }
    gtk_box_pack_start(GTK_BOX(holder), face, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(face), header(), FALSE, FALSE, 0);
    GtkWidget *sliders = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(sliders), status_sound_sliders(), FALSE, FALSE, 0);
    if (backlight) gtk_box_pack_start(GTK_BOX(sliders), brightness_row(), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(face), sliders, FALSE, FALSE, 0);
    grid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    status_style(grid, "fg-qs-grid");
    gtk_box_pack_start(GTK_BOX(face), grid, FALSE, FALSE, 0);
    for (guint i = 0; i < pills->len; i++) {
        Pill *pill = g_ptr_array_index(pills, i);
        if (pill->sync) pill->sync(pill);
    }
    relayout();

    visible = 0;
    closing = FALSE;
    place_face();
    if (x11) {
        int width = WIDTH + (flat ? 0 : 2 * SHADOW);
        gtk_window_move(GTK_WINDOW(window), area.x + area.width - width - (flat ? 8 : 0),
                        area.y + BAR_HEIGHT + (flat ? 6 : -8));
        g_signal_connect(window, "size-allocate", G_CALLBACK(shape_flat), NULL);
        g_signal_connect(window, "size-allocate", G_CALLBACK(keep_right), NULL);
        g_signal_connect(window, "map-event", G_CALLBACK(grab_pointer), NULL);
    }
    gtk_widget_show_all(window);
    if (!x11) catcher = fg_outside_catcher_new(monitor, status_close);
    gtk_window_set_focus(GTK_WINDOW(window), NULL);
    animate(TRUE);
}

static void status_clicked(GtkButton *button, gpointer data) {
    GdkMonitor *monitor = data;
    if (window && !closing) {
        status_close();
        return;
    }
    if (window) {
        if (panel_monitor == monitor) {
            if (!x11) {
                gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
                if (!catcher) catcher = fg_outside_catcher_new(monitor, status_close);
            } else grab_pointer(window, NULL, NULL);
            animate(TRUE);
            return;
        }
        gtk_widget_destroy(window);
    }
    open_panel(GTK_WIDGET(button), monitor);
}

static gboolean status_scrolled(GtkWidget *widget, GdkEventScroll *event, gpointer data);

static const char stylesheet[] =
    /* The bar's pill of status icons. */
    ".fg-surface button.fg-qs-status {padding:2px 10px; border-radius:10px;}"
    ".fg-surface button.fg-qs-status.open {background:alpha(@stillo_ink,0.14);}"
    ".fg-qs-percent {font-size:12px; font-weight:600; font-feature-settings:'tnum';}"
    /* The card: rounded, translucent, softly lifted. */
    "window.fg-qs-window {background:transparent;}"
    ".fg-qs {background-color:@stillo_surface; color:@stillo_ink; border-radius:22px;"
    " border:1px solid alpha(@stillo_ink,0.10); padding:14px;"
    " box-shadow:0 1px 0 alpha(white,0.08) inset, 0 10px 24px alpha(black,0.30), 0 2px 6px alpha(black,0.18);}"
    ".fg-light .fg-qs {background-color:@stillo_surface;"
    " box-shadow:0 1px 0 alpha(white,0.8) inset, 0 10px 24px alpha(black,0.16), 0 2px 6px alpha(black,0.10);}"
    ".fg-qs-flat .fg-qs {box-shadow:none; background-color:@stillo_surface; border-radius:18px;}"
    /* Header. */
    ".fg-qs-title {font-size:13px; font-weight:700; padding-left:4px;}"
    ".fg-qs-chip {background:alpha(@stillo_ink,0.07); border-radius:15px; padding:5px 11px; font-size:12px;"
    " font-weight:600; font-feature-settings:'tnum';}"
    ".fg-surface button.fg-qs-round {min-width:36px; min-height:36px; padding:0; border-radius:18px;"
    " background:alpha(@stillo_ink,0.08); transition:background 160ms ease;}"
    ".fg-surface button.fg-qs-round:hover {background:alpha(@stillo_ink,0.15);}"
    ".fg-surface button.fg-qs-round.open {background:@stillo_accent; color:@stillo_on_accent;}"
    /* Sliders. */
    ".fg-qs-slider-row {padding:0 2px;}"
    ".fg-surface button.fg-qs-slider-icon, .fg-qs-slider-icon {min-width:32px; min-height:32px; padding:0;"
    " border-radius:16px;}"
    ".fg-surface button.fg-qs-slider-icon.muted {color:@stillo_muted;}"
    ".fg-qs-slider {margin:0 4px;}"
    ".fg-qs-slider trough {min-height:6px; border-radius:3px; background:alpha(@stillo_ink,0.13); border:none;}"
    ".fg-qs-slider highlight {min-height:6px; border-radius:3px; background:@stillo_accent; border:none;}"
    ".fg-qs-slider.muted highlight {background:alpha(@stillo_ink,0.35);}"
    ".fg-qs-slider slider {min-width:18px; min-height:18px; margin:-7px; border-radius:10px; background:white;"
    " border:1px solid alpha(black,0.12); box-shadow:0 1px 3px alpha(black,0.30); transition:none;}"
    ".fg-qs-slider slider:hover {box-shadow:0 0 0 4px alpha(@stillo_accent,0.25), 0 1px 3px alpha(black,0.3);}"
    /* Pill toggles: grey at rest, blue when on, a separate arrow for the submenu. */
    ".fg-qs-row-of-pills {margin-top:10px;}"
    ".fg-qs-row-of-pills.first {margin-top:0;}"
    ".fg-qs-toggle {background:alpha(@stillo_ink,0.08); border-radius:26px; min-height:52px;"
    " transition:background 180ms ease, color 180ms ease;}"
    ".fg-qs-toggle:hover {background:alpha(@stillo_ink,0.12);}"
    ".fg-qs-toggle.active {background:@stillo_accent; color:@stillo_on_accent;}"
    ".fg-qs-toggle.active:hover {background:shade(@stillo_accent,1.06);}"
    ".fg-qs-toggle.busy {opacity:0.7;}"
    ".fg-surface button.fg-qs-toggle-main {padding:6px 6px 6px 15px; border-radius:26px; background:none;}"
    ".fg-qs-toggle.has-menu button.fg-qs-toggle-main {border-radius:26px 0 0 26px;}"
    ".fg-surface .fg-qs-toggle button.fg-qs-toggle-main:hover {background:none;}"
    ".fg-qs-toggle-title {font-size:13px; font-weight:600;}"
    ".fg-qs-toggle-subtitle {font-size:11.5px; opacity:0.72;}"
    ".fg-surface button.fg-qs-arrow {min-width:34px; padding:0; border-radius:0 26px 26px 0;"
    " border-left:1px solid alpha(@stillo_ink,0.10); background:none;}"
    ".fg-qs-toggle.active button.fg-qs-arrow {border-left-color:alpha(@stillo_on_accent,0.25);}"
    ".fg-surface button.fg-qs-arrow:hover {background:alpha(@stillo_ink,0.08);}"
    ".fg-surface .fg-qs-toggle.active button.fg-qs-arrow:hover {background:alpha(black,0.10);}"
    ".fg-surface button.fg-qs-slider-row-arrow {border:none; border-radius:16px; min-width:32px; min-height:32px;}"
    "button.fg-qs-arrow image {-gtk-icon-transform:rotate(0deg); transition:-gtk-icon-transform 220ms ease;}"
    "button.fg-qs-arrow.open image {-gtk-icon-transform:rotate(90deg);}"
    /* Submenus. */
    ".fg-qs-menu {background:mix(@stillo_surface,@stillo_ink,0.05); border:1px solid alpha(@stillo_ink,0.08);"
    " box-shadow:0 1px 2px alpha(black,0.12) inset;"
    " border-radius:18px; padding:10px 8px 8px; margin-top:6px;}"
    ".fg-qs-menu-head {padding:0 6px 6px;}"
    ".fg-qs-menu-badge {background:@stillo_accent; color:@stillo_on_accent; border-radius:15px;"
    " min-width:30px; min-height:30px;}"
    ".fg-qs-menu-title {font-size:14px; font-weight:700;}"
    ".fg-surface button.fg-qs-row {padding:7px 10px; border-radius:11px; min-height:22px; font-size:13px;}"
    ".fg-surface button.fg-qs-row:hover {background:alpha(@stillo_ink,0.07);}"
    ".fg-surface button.fg-qs-row:disabled {opacity:0.55; background:none;}"
    ".fg-surface button.fg-qs-row.selected {font-weight:600;}"
    ".fg-qs-check {color:@stillo_accent;}"
    ".fg-surface button.fg-qs-row.fg-qs-link {color:@stillo_accent; font-weight:600;}"
    ".fg-qs-heading {font-size:11px; font-weight:700; color:@stillo_muted; padding:8px 10px 3px;"
    " letter-spacing:0.4px;}"
    ".fg-qs-detail {font-size:11.5px; color:@stillo_muted;}"
    ".fg-qs-note {padding:4px 10px;}"
    ".fg-qs-info {padding:3px 10px; font-size:12px; font-feature-settings:'tnum';}"
    ".fg-qs-separator {margin:6px 8px; background:alpha(@stillo_ink,0.08); min-height:1px;}"
    ".fg-qs-menu-slider {padding:4px 10px 6px;}"
    ".fg-qs-password {padding:4px 6px 8px 36px;}"
    ".fg-qs-password entry {border-radius:10px; min-height:32px; background:alpha(@stillo_ink,0.06);"
    " border:1px solid alpha(@stillo_ink,0.12); box-shadow:none; color:@stillo_ink; padding:0 10px;}"
    ".fg-qs-password entry:focus {border-color:@stillo_accent; box-shadow:0 0 0 3px alpha(@stillo_accent,0.28);}"
    ".fg-surface button.fg-qs-connect {background:@stillo_accent; color:@stillo_on_accent; border-radius:10px;"
    " padding:4px 14px; font-weight:600;}"
    ".fg-surface button.fg-qs-connect:hover {background:shade(@stillo_accent,1.08);}"
    ".fg-qs-error {color:@stillo_danger; font-size:11.5px; padding:0 10px 4px 36px;}"
    ".fg-qs-scroll, .fg-qs-scroll viewport {background:transparent; border:none;}"
    ".fg-qs-scroll undershoot.top, .fg-qs-scroll undershoot.bottom {background:none;}"
    ".fg-qs-app-row {padding:2px 6px 2px 10px;}"
    ".fg-qs-app-name {font-size:12px;}"
    ".fg-qs switch {border-radius:14px; min-height:22px;}"
    ".fg-qs switch slider {border-radius:12px; min-width:22px; min-height:22px;}";

static void init(void) {
    if (pills) return;
    GdkDisplay *display = gdk_display_get_default();
    x11 = GDK_IS_X11_DISPLAY(display);
    pills = g_ptr_array_new();
    bars = g_ptr_array_new();
    expanders = g_ptr_array_new_with_free_func(expander_free);
    profiles = g_ptr_array_new_with_free_func(g_free);
    plugin_pills = g_ptr_array_new_with_free_func(pill_free);
    session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    GtkCssProvider *css = gtk_css_provider_new();
    GError *error = NULL;
    if (!gtk_css_provider_load_from_data(css, stylesheet, -1, &error)) {
        g_printerr("Stillo quick settings style: %s\n", error->message);
        g_clear_error(&error);
    }
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    g_object_unref(css);

    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "night-light-enabled")) {
        desktop_settings = g_settings_new("org.stillo.desktop");
        g_signal_connect(desktop_settings, "changed", G_CALLBACK(settings_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "color-scheme")) {
        interface_settings = g_settings_new("org.gnome.desktop.interface");
        g_signal_connect(interface_settings, "changed::color-scheme", G_CALLBACK(settings_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    fg_night_light_init();

    /* Order of the grid. */
    status_network_init();
    status_bluetooth_init();
    status_phone_init();
    power_pill.sync = power_sync;
    power_pill.menu = power_menu;
    status_pill_register(&power_pill);
    night_pill.sync = night_sync;
    night_pill.toggle = night_toggle;
    night_pill.menu = night_menu;
    status_pill_register(&night_pill);
    dark_pill.sync = dark_sync;
    dark_pill.toggle = dark_toggle;
    status_pill_register(&dark_pill);
    dnd_pill.sync = dnd_sync;
    dnd_pill.toggle = dnd_toggle;
    status_pill_register(&dnd_pill);
    status_sound_init();
    find_backlight();

    if (system_bus) {
        g_dbus_connection_signal_subscribe(system_bus, UPOWER, "org.freedesktop.DBus.Properties",
            "PropertiesChanged", DISPLAY_DEVICE, NULL, G_DBUS_SIGNAL_FLAGS_NONE, system_props_changed, NULL, NULL);
        g_dbus_connection_signal_subscribe(system_bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            "/org/freedesktop/UPower/PowerProfiles", NULL, G_DBUS_SIGNAL_FLAGS_NONE, system_props_changed, NULL, NULL);
        g_dbus_connection_signal_subscribe(system_bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            "/net/hadess/PowerProfiles", NULL, G_DBUS_SIGNAL_FLAGS_NONE, system_props_changed, NULL, NULL);
        fetch_battery();
        fetch_profiles();
    }
    if (session_bus) {
        g_dbus_connection_signal_subscribe(session_bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            DUNST_PATH, DUNST_CMD, G_DBUS_SIGNAL_FLAGS_NONE, dunst_changed, NULL, NULL);
        g_dbus_connection_signal_subscribe(session_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
            "NameOwnerChanged", "/org/freedesktop/DBus", DUNST, G_DBUS_SIGNAL_FLAGS_NONE, dunst_changed, NULL, NULL);
        fetch_dnd();
    }
    fg_quick_settings_init(plugins_changed);
}

GtkWidget *fg_status_button_new(GdkMonitor *monitor) {
    init();
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    status_style(button, "fg-qs-status");
    gtk_widget_set_tooltip_text(button, "Quick settings: network, sound, power and more");
    atk_object_set_name(gtk_widget_get_accessible(button), "Quick settings");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_add(GTK_CONTAINER(button), row);
    const char *keys[] = {"fg-net", "fg-vpn", "fg-bt", "fg-sound", "fg-battery"};
    for (size_t i = 0; i < G_N_ELEMENTS(keys); i++) {
        GtkWidget *image = image_new("image-missing", 16);
        gtk_widget_set_no_show_all(image, TRUE);
        gtk_box_pack_start(GTK_BOX(row), image, FALSE, FALSE, 0);
        g_object_set_data(G_OBJECT(button), keys[i], image);
        if (g_str_equal(keys[i], "fg-battery")) {
            GtkWidget *percent = gtk_label_new(NULL);
            status_style(percent, "fg-qs-percent");
            gtk_widget_set_no_show_all(percent, TRUE);
            gtk_box_pack_start(GTK_BOX(row), percent, FALSE, FALSE, 0);
            g_object_set_data(G_OBJECT(button), "fg-percent", percent);
        }
    }
    GtkWidget *power = image_new("system-shutdown-symbolic", 16);
    gtk_box_pack_start(GTK_BOX(row), power, FALSE, FALSE, 0);
    g_signal_connect(button, "clicked", G_CALLBACK(status_clicked), monitor);
    gtk_widget_add_events(button, GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    g_signal_connect(button, "scroll-event", G_CALLBACK(status_scrolled), NULL);
    g_ptr_array_add(bars, button);
    g_signal_connect_swapped(button, "destroy", G_CALLBACK(g_ptr_array_remove), bars);
    sync_bars();
    return button;
}

/* Scrolling on the status pill changes the output volume, as on most desktops. */
static gboolean status_scrolled(GtkWidget *widget, GdkEventScroll *event, gpointer data) {
    (void)widget; (void)data;
    double dx = 0, dy = 0;
    if (event->direction == GDK_SCROLL_UP) status_sound_step(5);
    else if (event->direction == GDK_SCROLL_DOWN) status_sound_step(-5);
    else if (event->direction == GDK_SCROLL_SMOOTH && gdk_event_get_scroll_deltas((GdkEvent *)event, &dx, &dy) && dy)
        status_sound_step(dy < 0 ? 2 : -2);
    return TRUE;
}
