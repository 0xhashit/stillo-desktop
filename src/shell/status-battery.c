/* The laptop battery, through UPower's display device: the drawn battery in the top bar (with its
 * percentage), the battery chip at the top of the quick settings panel, and the low-battery warnings.
 *
 * Desktops have no battery, so nothing shows there: UPower's display device is then absent or a UPS.
 * UPower is D-Bus activated on most systems (Arch does not enable upower.service), so the shell watches the
 * name with auto start; asking with NO_AUTO_START left the bar empty on laptops where nothing else had
 * started the daemon yet, such as the live ISO.
 *
 * The glyph is drawn rather than taken from the icon theme so it reads like a Mac's: a rounded outline with a
 * small cap, filled to the charge. It fills with the accent blue while charging (with a bolt), the text color
 * on battery, and a soft red only at 10% or less. */
#define _GNU_SOURCE
#include "status.h"
#include <math.h>

#define UPOWER "org.freedesktop.UPower"
#define DISPLAY_DEVICE "/org/freedesktop/UPower/devices/DisplayDevice"
#define NOTIFY "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"

/* UPower Device.State */
enum { STATE_UNKNOWN, STATE_CHARGING, STATE_DISCHARGING, STATE_EMPTY, STATE_FULL, STATE_PENDING_CHARGE,
       STATE_PENDING_DISCHARGE };

static GDBusConnection *system_bus, *session_bus;
static GSettings *settings;   /* org.stillo.desktop, when it has the battery keys */
static gboolean present;
static double percent;
static guint32 state;
static gint64 to_empty, to_full;
static GPtrArray *glyphs;     /* drawing areas to redraw */
static int warned = 101;      /* the lowest level warned about since the battery last charged */
static guint32 notice_id;     /* the open low-battery notification */

gboolean status_battery_present(void) { return present; }
double status_battery_percent(void) { return percent; }

gboolean status_battery_charging(void) {
    return present && (state == STATE_CHARGING || state == STATE_PENDING_CHARGE);
}

static gboolean on_battery(void) {
    return present && (state == STATE_DISCHARGING || state == STATE_EMPTY || state == STATE_PENDING_DISCHARGE);
}

char *status_battery_duration(gint64 seconds) {
    int minutes = (int)((seconds + 30) / 60);
    if (minutes < 60) return g_strdup_printf("%d min", MAX(minutes, 1));
    if (minutes % 60 == 0) return g_strdup_printf("%d h", minutes / 60);
    return g_strdup_printf("%d h %02d min", minutes / 60, minutes % 60);
}

const char *status_battery_state_text(void) {
    if (!present) return NULL;
    switch (state) {
    case STATE_CHARGING: return "Charging";
    case STATE_FULL: return "Fully charged";
    case STATE_DISCHARGING: case STATE_EMPTY: case STATE_PENDING_DISCHARGE: return "On battery";
    case STATE_PENDING_CHARGE: return "Not charging";   /* plugged in, held by the firmware's charge limit */
    default: return "Plugged in";
    }
}

/* "2 h 15 min left", "40 min until full", or NULL while UPower is still estimating. */
char *status_battery_time_text(void) {
    if (!present) return NULL;
    if (status_battery_charging() && to_full > 0) {
        g_autofree char *d = status_battery_duration(to_full);
        return g_strdup_printf("%s until full", d);
    }
    if (on_battery() && to_empty > 0) {
        g_autofree char *d = status_battery_duration(to_empty);
        return g_strdup_printf("%s left", d);
    }
    return NULL;
}

/* "73% · Charging · 40 min until full" */
char *status_battery_summary(void) {
    if (!present) return NULL;
    g_autofree char *time = status_battery_time_text();
    GString *s = g_string_new(NULL);
    g_string_append_printf(s, "%.0f%%", percent);
    const char *st = status_battery_state_text();
    if (st && !on_battery()) g_string_append_printf(s, " · %s", st);
    if (time) g_string_append_printf(s, " · %s", time);
    return g_string_free(s, FALSE);
}

/* ---- the glyph ---- */

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

static void draw_level(GtkWidget *widget, cairo_t *cr, double x, double y, double scale, double value,
                       gboolean plugged, gboolean bolt, gboolean low) {
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA fg, accent = {0.26, 0.52, 0.96, 1}, on_accent = {1, 1, 1, 1};
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &fg);
    gtk_style_context_lookup_color(style, "stillo_accent", &accent);
    gtk_style_context_lookup_color(style, "stillo_on_accent", &on_accent);
    double level = CLAMP(value, 0, 100) / 100.0;

    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, scale, scale);
    /* body 22 x 11.5 with a 1.6 x 4 cap, in a 25 x 12 box */
    cairo_set_line_width(cr, 1.1);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, fg.alpha * 0.5);
    rounded(cr, 0.55, 0.55, 22, 11, 3.3);
    cairo_stroke(cr);
    rounded(cr, 23.3, 4, 1.7, 4, 0.85);
    cairo_fill(cr);
    double inner = 18.8 * level;
    if (inner > 0.3) {
        rounded(cr, 2.1, 2.1, MAX(inner, 1.8), 7.9, 1.6);
        if (plugged) cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        else if (low) cairo_set_source_rgba(cr, 0.91, 0.36, 0.33, 1);
        else cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, fg.alpha * 0.92);
        cairo_fill(cr);
    }
    if (bolt) {
        /* A bolt over the middle, outlined so it stays readable over the fill and the empty part alike. */
        cairo_move_to(cr, 12.9, 1.2);
        cairo_line_to(cr, 7.6, 6.9);
        cairo_line_to(cr, 10.9, 6.9);
        cairo_line_to(cr, 9.7, 10.8);
        cairo_line_to(cr, 15, 5.1);
        cairo_line_to(cr, 11.7, 5.1);
        cairo_close_path(cr);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 1.6);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.28);
        cairo_stroke_preserve(cr);
        cairo_set_source_rgba(cr, on_accent.red, on_accent.green, on_accent.blue, 1);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

void status_battery_draw(GtkWidget *widget, cairo_t *cr, double x, double y, double scale) {
    draw_level(widget, cr, x, y, scale, percent, status_battery_charging() || state == STATE_FULL,
               status_battery_charging(), on_battery() && percent <= 10.5);
}

static gboolean level_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    int level = GPOINTER_TO_INT(data);
    gboolean plugged = level < 0;
    if (plugged) level = -level - 1;
    double h = gtk_widget_get_allocated_height(widget), w = gtk_widget_get_allocated_width(widget);
    draw_level(widget, cr, floor((w - 25) / 2), floor((h - 12) / 2), 1, level, plugged, plugged && level < 100,
               !plugged && level <= 10);
    return TRUE;
}

GtkWidget *status_battery_level_new(int level, gboolean plugged) {
    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_set_size_request(area, 26, 16);
    gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
    g_signal_connect(area, "draw", G_CALLBACK(level_draw), GINT_TO_POINTER(plugged ? -level - 1 : level));
    return area;
}

static gboolean glyph_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    double h = gtk_widget_get_allocated_height(widget);
    double w = gtk_widget_get_allocated_width(widget);
    status_battery_draw(widget, cr, floor((w - 25) / 2), floor((h - 12) / 2), 1);
    return TRUE;
}

GtkWidget *status_battery_glyph_new(void) {
    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_set_size_request(area, 26, 16);
    gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
    g_signal_connect(area, "draw", G_CALLBACK(glyph_draw), NULL);
    g_ptr_array_add(glyphs, area);
    g_signal_connect_swapped(area, "destroy", G_CALLBACK(g_ptr_array_remove), glyphs);
    return area;
}

gboolean status_battery_show_percentage(void) {
    return !settings || g_settings_get_boolean(settings, "battery-show-percentage");
}

/* ---- low-battery warnings ---- */

static void notified(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) g_variant_get(reply, "(u)", &notice_id);
}

static void close_notice(void) {
    if (!notice_id || !session_bus) return;
    g_dbus_connection_call(session_bus, NOTIFY, NOTIFY_PATH, NOTIFY, "CloseNotification",
                           g_variant_new("(u)", notice_id), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
    notice_id = 0;
}

static void warn(int level) {
    if (!session_bus) return;
    gboolean urgent = level <= 5;   /* critical (sticky, red-edged in dunst) only at the very end */
    g_autofree char *time = to_empty > 0 ? status_battery_duration(to_empty) : NULL;
    g_autofree char *body = time
        ? g_strdup_printf("%.0f%% left, about %s. %s", percent, time,
                          level <= 10 ? "Plug in your computer now." : "Plug in your computer soon.")
        : g_strdup_printf("%.0f%% left. %s", percent,
                          level <= 10 ? "Plug in your computer now." : "Plug in your computer soon.");
    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(urgent ? 2 : 1));
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("device"));
    g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("org.stillo.Settings"));
    g_dbus_connection_call(session_bus, NOTIFY, NOTIFY_PATH, NOTIFY, "Notify",
        g_variant_new("(susss@asa{sv}i)", "Power", notice_id,
                      level <= 10 ? "battery-level-0-symbolic" : "battery-level-20-symbolic",
                      level <= 10 ? "Battery Very Low" : "Low Battery", body, g_variant_new_strv(NULL, 0), &hints,
                      urgent ? 0 : 10000),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, notified, NULL);
}

static void check_low(void) {
    if (!on_battery()) {
        warned = 101;
        close_notice();
        return;
    }
    if (settings && !g_settings_get_boolean(settings, "battery-low-warning")) return;
    int first = settings ? g_settings_get_int(settings, "battery-low-level") : 20;
    int levels[] = {first, 10, 5};
    int hit = 101;
    for (size_t i = 0; i < G_N_ELEMENTS(levels); i++)
        if (levels[i] <= first && percent <= levels[i] + 0.5 && levels[i] < hit) hit = levels[i];
    if (hit < warned) {
        warned = hit;
        warn(hit);
    }
}

static void notice_closed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)data;
    (void)signal;
    guint32 id = 0, reason = 0;
    g_variant_get(params, "(uu)", &id, &reason);
    if (id == notice_id) notice_id = 0;
}

/* ---- UPower ---- */

static void read_props(GVariant *props) {
    gboolean is_present = FALSE;
    guint32 kind = 0;
    g_variant_lookup(props, "IsPresent", "b", &is_present);
    g_variant_lookup(props, "Type", "u", &kind);
    g_variant_lookup(props, "Percentage", "d", &percent);
    g_variant_lookup(props, "State", "u", &state);
    g_variant_lookup(props, "TimeToEmpty", "x", &to_empty);
    g_variant_lookup(props, "TimeToFull", "x", &to_full);
    present = is_present && kind == 2; /* 2: a battery; a desktop's UPS is 3 and stays hidden */
}

static void got_device(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_autoptr(GVariant) props = g_variant_get_child_value(reply, 0);
    read_props(props);
    check_low();
    for (guint i = 0; i < glyphs->len; i++) gtk_widget_queue_draw(g_ptr_array_index(glyphs, i));
    status_changed();
}

static void fetch(void) {
    g_dbus_connection_call(system_bus, UPOWER, DISPLAY_DEVICE, "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.freedesktop.UPower.Device"), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, got_device, NULL);
}

static void device_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    fetch();
}

static void appeared(GDBusConnection *connection, const char *name, const char *owner, gpointer data) {
    (void)connection; (void)name; (void)owner; (void)data;
    fetch();
}

static void vanished(GDBusConnection *connection, const char *name, gpointer data) {
    (void)connection; (void)name; (void)data;
    if (!present) return;
    present = FALSE;
    status_changed();
}

static void settings_changed(GSettings *s, const char *key, gpointer data) {
    (void)s; (void)data;
    if (g_str_has_prefix(key, "battery-low")) {
        warned = 101;   /* a new level warns again at once when the battery is already below it */
        check_low();
    }
    status_changed();
}

void status_battery_init(void) {
    if (glyphs) return;
    glyphs = g_ptr_array_new();
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "battery-low-level")) {
        settings = g_settings_new("org.stillo.desktop");
        g_signal_connect(settings, "changed", G_CALLBACK(settings_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    if (session_bus) {
        g_dbus_connection_signal_subscribe(session_bus, NULL, NOTIFY, "NotificationClosed", NOTIFY_PATH, NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, notice_closed, NULL, NULL);
    }
    if (!system_bus) return;
    g_dbus_connection_signal_subscribe(system_bus, UPOWER, "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                       DISPLAY_DEVICE, NULL, G_DBUS_SIGNAL_FLAGS_NONE, device_changed, NULL, NULL);
    /* Auto start: upowerd is D-Bus activated wherever upower.service is not enabled. */
    g_bus_watch_name_on_connection(system_bus, UPOWER, G_BUS_NAME_WATCHER_FLAGS_AUTO_START, appeared, vanished,
                                   NULL, NULL);
}
