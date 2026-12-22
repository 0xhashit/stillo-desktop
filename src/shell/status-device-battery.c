/* Batteries of Bluetooth devices: levels that only UPower knows, and the low-battery warnings.
 *
 * BlueZ reports the battery of most headphones, mice and keyboards itself (org.bluez.Battery1), which
 * status-bluetooth.c reads. Game controllers and some keyboards report theirs through the kernel instead, so
 * UPower lists them; they are matched by Bluetooth address, which is their serial or part of the kernel's name.
 *
 * A device warns once at device-battery-level and once more at 10%, until it charges again. The reading must
 * hold for a few seconds first, because headphones often report a stale or zero level while they connect. */
#define _GNU_SOURCE
#include "status.h"
#include <string.h>

#define UPOWER "org.freedesktop.UPower"
#define UPOWER_PATH "/org/freedesktop/UPower"
#define NOTIFY "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"
#define SETTLE_SECONDS 5
#define VERY_LOW 10

typedef struct {
    char *serial, *native;
    int percent;
    gboolean charging;
} Reading;

typedef struct {
    char *name;
    int percent;
    gboolean connected, charging;
    int warned;          /* the lowest level warned about since it last charged; 101: none */
    guint settle;
    guint32 notice_id;
} Watch;

static GDBusConnection *system_bus, *session_bus;
static GSettings *settings;      /* org.stillo.desktop, when it has the device battery keys */
static GPtrArray *readings;      /* Reading, from the last complete listing */
static GPtrArray *incoming;      /* the listing under way */
static guint pending, refresh_source;
static gboolean listing, again;
static GHashTable *watches;      /* address -> Watch, kept across reconnections */
static void (*readings_changed)(void);

/* ---- low-battery warnings ---- */

static int warn_level(void) {
    return settings ? g_settings_get_int(settings, "device-battery-level") : 20;
}

gboolean status_device_battery_low(int percent, gboolean charging) {
    return percent > 0 && !charging && percent <= warn_level();
}

static void close_notice(Watch *w) {
    if (!w->notice_id || !session_bus) return;
    g_dbus_connection_call(session_bus, NOTIFY, NOTIFY_PATH, NOTIFY, "CloseNotification",
                           g_variant_new("(u)", w->notice_id), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
    w->notice_id = 0;
}

static void notified(GObject *source, GAsyncResult *result, gpointer data) {
    Watch *w = data;   /* watches live as long as the shell */
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    g_variant_get(reply, "(u)", &w->notice_id);
    if (!w->connected || w->charging) close_notice(w);
}

static void notice_closed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(uu)"))) return;
    guint32 id = 0, reason = 0;
    g_variant_get(params, "(uu)", &id, &reason);
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, watches);
    while (g_hash_table_iter_next(&it, NULL, &value))
        if (((Watch *)value)->notice_id == id) ((Watch *)value)->notice_id = 0;
}

/* A path rather than a name: dunst finds names only in themes it can index. */
static char *notice_icon(void) {
    g_autoptr(GtkIconInfo) info = gtk_icon_theme_lookup_icon(gtk_icon_theme_get_default(), "stillo-battery-low", 64, 0);
    const char *file = info ? gtk_icon_info_get_filename(info) : NULL;
    return g_strdup(file ? file : "battery-low");
}

static void warn(Watch *w) {
    if (!session_bus) return;
    g_autofree char *icon = notice_icon();
    gboolean very = w->percent <= VERY_LOW;
    g_autofree char *title = g_strdup_printf("%s: %s", w->name, very ? "Battery Very Low" : "Low Battery");
    g_autofree char *body = g_strdup_printf("%d%% left. Charge it %s.", w->percent, very ? "now" : "soon");
    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(1));
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("device"));
    g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("org.stillo.Settings"));
    g_dbus_connection_call(session_bus, NOTIFY, NOTIFY_PATH, NOTIFY, "Notify",
        g_variant_new("(susss@asa{sv}i)", "Bluetooth", w->notice_id, icon, title, body,
                      g_variant_new_strv(NULL, 0), &hints, 10000),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, notified, w);
}

/* The level a warning is due for, or 101. */
static int due(const Watch *w) {
    if (!w->connected || w->charging || w->percent <= 0) return 101;
    if (settings && !g_settings_get_boolean(settings, "device-battery-warning")) return 101;
    int first = warn_level(), hit = 101;
    if (w->percent <= first) hit = first;
    if (w->percent <= VERY_LOW) hit = MIN(hit, VERY_LOW);
    return hit < w->warned ? hit : 101;
}

static gboolean settled(gpointer data) {
    Watch *w = data;
    w->settle = 0;
    int hit = due(w);
    if (hit <= 100) {
        w->warned = hit;
        warn(w);
    }
    return G_SOURCE_REMOVE;
}

static void consider(Watch *w) {
    if (due(w) <= 100) {
        if (!w->settle) w->settle = g_timeout_add_seconds(SETTLE_SECONDS, settled, w);
    } else if (w->settle) {
        g_source_remove(w->settle);
        w->settle = 0;
    }
}

void status_device_battery_update(const char *address, const char *name, gboolean connected, int percent,
                                  gboolean charging) {
    if (!watches || !address) return;
    Watch *w = g_hash_table_lookup(watches, address);
    if (!w) {
        if (!connected || percent < 0) return;
        w = g_new0(Watch, 1);
        w->warned = 101;
        g_hash_table_insert(watches, g_strdup(address), w);
    }
    if (g_strcmp0(w->name, name)) {
        g_free(w->name);
        w->name = g_strdup(name ? name : "Bluetooth device");
    }
    w->connected = connected;
    w->charging = charging;
    w->percent = percent;
    /* Levels wobble by a few percent and some devices report in steps, so only a clear rise counts as charged. */
    if (connected && (charging || percent > warn_level() + 5)) {
        w->warned = 101;
        close_notice(w);
    }
    if (!connected) close_notice(w);
    consider(w);
}

static void settings_changed(GSettings *s, const char *key, gpointer data) {
    (void)s; (void)data;
    if (!g_str_has_prefix(key, "device-battery-")) return;
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, watches);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        ((Watch *)value)->warned = 101;   /* a new level warns again when a device is already below it */
        consider(value);
    }
    status_changed();
}

/* ---- UPower ---- */

static void reading_free(gpointer data) {
    Reading *r = data;
    g_free(r->serial); g_free(r->native); g_free(r);
}

gboolean status_device_battery_lookup(const char *address, int *percent, gboolean *charging) {
    if (!address || !*address) return FALSE;
    for (guint i = 0; readings && i < readings->len; i++) {
        const Reading *r = g_ptr_array_index(readings, i);
        if ((r->serial && !g_ascii_strcasecmp(r->serial, address)) || (r->native && strcasestr(r->native, address))) {
            *percent = r->percent;
            *charging = r->charging;
            return TRUE;
        }
    }
    return FALSE;
}

static void list_devices(void);

static void listing_done(void) {
    listing = FALSE;
    g_clear_pointer(&readings, g_ptr_array_unref);
    readings = g_steal_pointer(&incoming);
    if (readings_changed) readings_changed();
    if (again) {
        again = FALSE;
        list_devices();
    }
}

static void got_reading(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) {
        g_autoptr(GVariant) props = g_variant_get_child_value(reply, 0);
        gboolean is_present = FALSE, supply = TRUE;
        double percent = 0;
        guint32 state = 0;
        const char *native = "", *serial = "";
        g_variant_lookup(props, "IsPresent", "b", &is_present);
        g_variant_lookup(props, "PowerSupply", "b", &supply);
        g_variant_lookup(props, "Percentage", "d", &percent);
        g_variant_lookup(props, "State", "u", &state);
        g_variant_lookup(props, "NativePath", "&s", &native);
        g_variant_lookup(props, "Serial", "&s", &serial);
        /* The computer's own battery is status-battery.c's, and BlueZ's own readings come from BlueZ. */
        if (is_present && !supply && !g_str_has_prefix(native, "/org/bluez/")) {
            Reading *r = g_new0(Reading, 1);
            r->serial = g_strdup(serial);
            r->native = g_strdup(native);
            r->percent = (int)(percent + 0.5);
            r->charging = state == 1 || state == 4 || state == 5;   /* charging, full, waiting to charge */
            g_ptr_array_add(incoming, r);
        }
    }
    if (!--pending) listing_done();
}

static void got_list(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    pending = 1;   /* held until every call below is out */
    if (reply) {
        g_autoptr(GVariantIter) it = NULL;
        const char *path;
        g_variant_get(reply, "(ao)", &it);
        while (g_variant_iter_next(it, "&o", &path)) {
            pending++;
            g_dbus_connection_call(system_bus, UPOWER, path, "org.freedesktop.DBus.Properties", "GetAll",
                g_variant_new("(s)", UPOWER ".Device"), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                5000, NULL, got_reading, NULL);
        }
    }
    if (!--pending) listing_done();
}

static void list_devices(void) {
    if (listing) {
        again = TRUE;
        return;
    }
    listing = TRUE;
    incoming = g_ptr_array_new_with_free_func(reading_free);
    g_dbus_connection_call(system_bus, UPOWER, UPOWER_PATH, UPOWER, "EnumerateDevices", NULL, G_VARIANT_TYPE("(ao)"),
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, got_list, NULL);
}

static gboolean list_due(gpointer data) {
    (void)data;
    refresh_source = 0;
    list_devices();
    return G_SOURCE_REMOVE;
}

static void upower_signal(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)iface; (void)signal; (void)params; (void)data;
    if (g_str_has_suffix(path, "/DisplayDevice")) return;
    if (!refresh_source) refresh_source = g_timeout_add(400, list_due, NULL);
}

/* status-battery.c starts the daemon; this only follows it. */
static void owner_changed(GDBusConnection *connection, const char *name, const char *owner, gpointer data) {
    (void)connection; (void)name; (void)owner; (void)data;
    list_devices();
}

static void owner_gone(GDBusConnection *connection, const char *name, gpointer data) {
    (void)connection; (void)name; (void)data;
    if (readings) list_devices();   /* fails, and so empties the readings */
}

void status_device_battery_init(void (*changed)(void)) {
    if (watches) return;
    readings_changed = changed;
    watches = g_hash_table_new(g_str_hash, g_str_equal);
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "device-battery-level")) {
        settings = g_settings_new("org.stillo.desktop");
        g_signal_connect(settings, "changed", G_CALLBACK(settings_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    if (session_bus)
        g_dbus_connection_signal_subscribe(session_bus, NULL, NOTIFY, "NotificationClosed", NOTIFY_PATH, NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, notice_closed, NULL, NULL);
    if (!system_bus) return;
    g_dbus_connection_signal_subscribe(system_bus, UPOWER, NULL, NULL, NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                       upower_signal, NULL, NULL);
    g_bus_watch_name_on_connection(system_bus, UPOWER, G_BUS_NAME_WATCHER_FLAGS_NONE, owner_changed, owner_gone,
                                   NULL, NULL);
}
