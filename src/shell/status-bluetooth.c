/* Bluetooth in the status panel: a pill that powers the first adapter, and a menu of paired devices to
 * connect or disconnect, with their battery level when BlueZ knows it. Pairing new devices stays in
 * Settings > Bluetooth, which owns the pairing agent. */
#include "status.h"

#define BLUEZ "org.bluez"

typedef struct {
    char *path, *name, *icon;
    gboolean paired, connected, busy;
    int battery; /* -1: unknown */
} Device;

static GDBusConnection *bus;
static char *adapter;
static gboolean powered, fetching, again;
static GPtrArray *devices; /* Device, paired only */
static guint refresh_source;
static Pill pill = {.id = "bluetooth"};

static void device_free(gpointer data) {
    Device *d = data;
    g_free(d->path); g_free(d->name); g_free(d->icon); g_free(d);
}

static void fetch(void);

static void objects_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    fetching = FALSE;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    GHashTable *busy = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < devices->len; i++) {
        Device *d = g_ptr_array_index(devices, i);
        if (d->busy) g_hash_table_add(busy, g_strdup(d->path));
    }
    g_ptr_array_set_size(devices, 0);
    g_clear_pointer(&adapter, g_free);
    powered = FALSE;
    if (reply) {
        GVariant *objects = g_variant_get_child_value(reply, 0);
        GVariantIter it;
        const char *path;
        GVariant *ifaces;
        g_variant_iter_init(&it, objects);
        while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            GVariant *p = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
            if (p && !adapter) {
                adapter = g_strdup(path);
                g_variant_lookup(p, "Powered", "b", &powered);
            }
            if (p) g_variant_unref(p);
            p = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
            if (p) {
                Device *d = g_new0(Device, 1);
                d->path = g_strdup(path);
                d->battery = -1;
                if (!g_variant_lookup(p, "Alias", "s", &d->name)) g_variant_lookup(p, "Name", "s", &d->name);
                g_variant_lookup(p, "Icon", "s", &d->icon);
                g_variant_lookup(p, "Paired", "b", &d->paired);
                g_variant_lookup(p, "Connected", "b", &d->connected);
                d->busy = g_hash_table_contains(busy, path);
                GVariant *b = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE("a{sv}"));
                guint8 level;
                if (b && g_variant_lookup(b, "Percentage", "y", &level)) d->battery = level;
                if (b) g_variant_unref(b);
                if (d->paired) g_ptr_array_add(devices, d);
                else device_free(d);
                g_variant_unref(p);
            }
            g_variant_unref(ifaces);
        }
        g_variant_unref(objects);
        g_variant_unref(reply);
    }
    g_hash_table_destroy(busy);
    status_changed();
    if (again) {
        again = FALSE;
        fetch();
    }
}

static void fetch(void) {
    if (!bus) return;
    if (fetching) {
        again = TRUE;
        return;
    }
    fetching = TRUE;
    g_dbus_connection_call(bus, BLUEZ, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, objects_ready, NULL);
}

static gboolean fetch_due(gpointer data) {
    (void)data;
    refresh_source = 0;
    fetch();
    return G_SOURCE_REMOVE;
}

static void bluez_signal(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    if (refresh_source) g_source_remove(refresh_source);
    refresh_source = g_timeout_add(150, fetch_due, NULL);
}

static int connected_count(const Device **first) {
    int count = 0;
    for (guint i = 0; i < devices->len; i++) {
        Device *d = g_ptr_array_index(devices, i);
        if (!d->connected) continue;
        if (!count && first) *first = d;
        count++;
    }
    return count;
}

static void bt_sync(Pill *p) {
    const Device *first = NULL;
    int count = powered ? connected_count(&first) : 0;
    g_autofree char *subtitle = !powered ? g_strdup("Off")
        : count == 1 ? g_strdup(first->name ? first->name : "1 device")
        : count > 1 ? g_strdup_printf("%d devices", count) : g_strdup("On");
    status_pill_set(p, powered ? "bluetooth-active-symbolic" : "bluetooth-disabled-symbolic", "Bluetooth",
                    subtitle, powered, adapter != NULL);
}

static void toggle(Pill *p) {
    (void)p;
    if (!adapter) return;
    powered = !powered;
    g_dbus_connection_call(bus, BLUEZ, adapter, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(powered)), NULL,
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, NULL, NULL);
    status_changed();
}

static void connect_done(GObject *source, GAsyncResult *result, gpointer data) {
    char *path = data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) g_variant_unref(reply);
    if (error) {
        g_message("Bluetooth: %s", error->message);
        g_error_free(error);
    }
    for (guint i = 0; i < devices->len; i++) {
        Device *d = g_ptr_array_index(devices, i);
        if (g_str_equal(d->path, path)) d->busy = FALSE;
    }
    g_free(path);
    fetch();
}

static void device_clicked(GtkButton *button, gpointer data) {
    (void)data;
    const char *path = g_object_get_data(G_OBJECT(button), "fg-path");
    Device *d = NULL;
    for (guint i = 0; i < devices->len; i++)
        if (g_str_equal(((Device *)g_ptr_array_index(devices, i))->path, path)) d = g_ptr_array_index(devices, i);
    if (!d || d->busy) return;
    d->busy = TRUE;
    g_dbus_connection_call(bus, BLUEZ, d->path, "org.bluez.Device1", d->connected ? "Disconnect" : "Connect", NULL,
        NULL, G_DBUS_CALL_FLAGS_NONE, 30000, NULL, connect_done, g_strdup(d->path));
    status_changed();
}

static const char *device_icon(const Device *d) {
    if (!d->icon) return "bluetooth-active-symbolic";
    if (g_str_has_prefix(d->icon, "audio-head")) return "audio-headphones-symbolic";
    if (g_str_has_prefix(d->icon, "audio")) return "audio-speakers-symbolic";
    if (g_str_equal(d->icon, "input-mouse")) return "input-mouse-symbolic";
    if (g_str_equal(d->icon, "input-keyboard")) return "input-keyboard-symbolic";
    if (g_str_equal(d->icon, "input-gaming")) return "input-gaming-symbolic";
    if (g_str_equal(d->icon, "phone")) return "phone-symbolic";
    if (g_str_has_prefix(d->icon, "computer")) return "computer-symbolic";
    return "bluetooth-active-symbolic";
}

static void menu(GtkWidget *box, gpointer data) {
    (void)data;
    if (!powered) {
        status_menu_heading(box, "Bluetooth is off");
    } else if (!devices->len) {
        status_menu_heading(box, "No paired devices");
    } else {
        status_menu_heading(box, "DEVICES");
        for (guint i = 0; i < devices->len; i++) {
            Device *d = g_ptr_array_index(devices, i);
            g_autofree char *detail = d->busy ? g_strdup(d->connected ? "Disconnecting…" : "Connecting…")
                : d->connected && d->battery >= 0 ? g_strdup_printf("Connected · battery %d%%", d->battery)
                : g_strdup(d->connected ? "Connected" : "Not connected");
            GtkWidget *row = status_menu_row(box, device_icon(d), d->name ? d->name : "Device", detail, d->connected);
            g_object_set_data_full(G_OBJECT(row), "fg-path", g_strdup(d->path), g_free);
            g_signal_connect(row, "clicked", G_CALLBACK(device_clicked), NULL);
        }
    }
    status_menu_settings(box, "Bluetooth Settings", "bluetooth");
}

const char *status_bluetooth_icon(void) {
    return powered && connected_count(NULL) > 0 ? "bluetooth-active-symbolic" : NULL;
}

void status_bluetooth_init(void) {
    devices = g_ptr_array_new_with_free_func(device_free);
    pill.sync = bt_sync;
    pill.toggle = toggle;
    pill.menu = menu;
    status_pill_register(&pill);
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) return;
    g_dbus_connection_signal_subscribe(bus, BLUEZ, NULL, NULL, NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, bluez_signal,
                                       NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", BLUEZ, G_DBUS_SIGNAL_FLAGS_NONE, bluez_signal, NULL, NULL);
    fetch();
}
