#include "settings.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *path, *name;
    gboolean powered, discovering;
} Adapter;
typedef struct {
    char *path, *adapter, *name, *address, *icon;
    gboolean paired, connected, named;
    int battery; /* percent, or -1 */
} BtDevice;
typedef struct {
    char *power_source, *battery, *power_service, *profile;
    const char *profile_path, *profile_interface;
    GPtrArray *profiles, *adapters, *bt_devices;
    GDBusConnection *bus;
    gboolean bluez_available;
} Devices;

static void free_adapter(gpointer data) {
    Adapter *a = data;
    g_free(a->path);
    g_free(a->name);
    g_free(a);
}
static void free_bt(gpointer data) {
    BtDevice *b = data;
    g_free(b->path);
    g_free(b->adapter);
    g_free(b->name);
    g_free(b->address);
    g_free(b->icon);
    g_free(b);
}
static void free_devices(gpointer data) {
    Devices *d = data;
    g_free(d->power_source);
    g_free(d->battery);
    g_free(d->power_service);
    g_free(d->profile);
    g_ptr_array_unref(d->profiles);
    g_ptr_array_unref(d->adapters);
    g_clear_pointer(&d->bt_devices, g_ptr_array_unref);
    g_clear_object(&d->bus);
    g_free(d);
}

static GVariant *call(GDBusConnection *bus, const char *service, const char *path, const char *interface,
                      const char *method, GVariant *args) {
    return bus ? g_dbus_connection_call_sync(bus, service, path, interface, method, args, NULL,
                                             G_DBUS_CALL_FLAGS_NO_AUTO_START, 1200, NULL, NULL)
               : NULL;
}
static GVariant *properties(GDBusConnection *bus, const char *service, const char *path,
                            const char *interface) {
    GVariant *r = call(bus, service, path, "org.freedesktop.DBus.Properties", "GetAll",
                       g_variant_new("(s)", interface));
    if (!r)
        return NULL;
    GVariant *props = g_variant_get_child_value(r, 0);
    g_variant_unref(r);
    return props;
}

static void set_done(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *error = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(obj), res, &error);
    if (r)
        g_variant_unref(r);
    if (error) {
        fg_error(error->message);
        g_error_free(error);
    }
    fg_refresh_later();
}
void fg_set_property(GDBusConnection *bus, const char *svc, const char *path, const char *interface,
                     const char *key, GVariant *value) {
    if (!bus) {
        fg_error("System bus is unavailable.");
        return;
    }
    g_dbus_connection_call(bus, svc, path, "org.freedesktop.DBus.Properties", "Set",
                           g_variant_new("(ssv)", interface, key, value), NULL, G_DBUS_CALL_FLAGS_NONE, 15000,
                           NULL, set_done, NULL);
}

static void power(Devices *d) {
    const char *up = "org.freedesktop.UPower", *root = "/org/freedesktop/UPower";
    GVariant *p = properties(d->bus, up, root, up);
    gboolean battery = FALSE;
    if (p) {
        if (g_variant_lookup(p, "OnBattery", "b", &battery))
            d->power_source = g_strdup(battery ? "Battery" : "External power");
        g_variant_unref(p);
    }
    p = properties(d->bus, up, "/org/freedesktop/UPower/devices/DisplayDevice",
                   "org.freedesktop.UPower.Device");
    if (p) {
        gboolean present = FALSE;
        double percent = 0;
        if (g_variant_lookup(p, "IsPresent", "b", &present) && present &&
            g_variant_lookup(p, "Percentage", "d", &percent))
            d->battery = g_strdup_printf("%.0f%%", percent);
        g_variant_unref(p);
    }
    const char *services[][2] = {
        {"org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"},
        {"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"}};
    for (guint i = 0; i < G_N_ELEMENTS(services); ++i) {
        p = properties(d->bus, services[i][0], services[i][1], services[i][0]);
        if (!p)
            continue;
        d->power_service = g_strdup(services[i][0]);
        d->profile_path = services[i][1];
        d->profile_interface = services[i][0];
        g_variant_lookup(p, "ActiveProfile", "s", &d->profile);
        GVariant *all = g_variant_lookup_value(p, "Profiles", G_VARIANT_TYPE("aa{sv}"));
        if (all) {
            GVariantIter it;
            GVariant *dict;
            g_variant_iter_init(&it, all);
            while ((dict = g_variant_iter_next_value(&it))) {
                char *id = NULL;
                if (g_variant_lookup(dict, "Profile", "s", &id))
                    g_ptr_array_add(d->profiles, id);
                g_variant_unref(dict);
            }
            g_variant_unref(all);
        }
        g_variant_unref(p);
        break;
    }
}
static void bluetooth(Devices *d) {
    GVariant *r =
        call(d->bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL);
    if (!r)
        return;
    d->bluez_available = TRUE;
    GVariant *objects = g_variant_get_child_value(r, 0);
    GVariantIter it;
    g_variant_iter_init(&it, objects);
    const char *path;
    GVariant *ifs;
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifs)) {
        GVariant *p = g_variant_lookup_value(ifs, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
        if (p) {
            Adapter *a = g_new0(Adapter, 1);
            a->path = g_strdup(path);
            g_variant_lookup(p, "Alias", "s", &a->name);
            g_variant_lookup(p, "Powered", "b", &a->powered);
            g_variant_lookup(p, "Discovering", "b", &a->discovering);
            g_ptr_array_add(d->adapters, a);
            g_variant_unref(p);
        }
        p = g_variant_lookup_value(ifs, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
        if (p) {
            BtDevice *b = g_new0(BtDevice, 1);
            b->path = g_strdup(path);
            b->battery = -1;
            g_variant_lookup(p, "Adapter", "o", &b->adapter);
            GVariant *named = g_variant_lookup_value(p, "Name", G_VARIANT_TYPE_STRING);
            b->named = named != NULL;
            if (named)
                g_variant_unref(named);
            if (!g_variant_lookup(p, "Alias", "s", &b->name))
                g_variant_lookup(p, "Name", "s", &b->name);
            GVariant *battery = g_variant_lookup_value(ifs, "org.bluez.Battery1", G_VARIANT_TYPE("a{sv}"));
            if (battery) {
                guchar percent;
                if (g_variant_lookup(battery, "Percentage", "y", &percent))
                    b->battery = percent;
                g_variant_unref(battery);
            }
            g_variant_lookup(p, "Address", "s", &b->address);
            g_variant_lookup(p, "Icon", "s", &b->icon);
            g_variant_lookup(p, "Paired", "b", &b->paired);
            g_variant_lookup(p, "Connected", "b", &b->connected);
            g_ptr_array_add(d->bt_devices, b);
            g_variant_unref(p);
        }
        g_variant_unref(ifs);
    }
    g_variant_unref(objects);
    g_variant_unref(r);
}

static void collect(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source;
    (void)cancel;
    Page page = GPOINTER_TO_INT(data);
    Devices *d = g_new0(Devices, 1);
    d->adapters = g_ptr_array_new_with_free_func(free_adapter);
    d->profiles = g_ptr_array_new_with_free_func(g_free);
    d->bt_devices = g_ptr_array_new_with_free_func(free_bt);
    /* GLib drops the shared system-bus connection with its last reference, and BlueZ ends a
     * client's discovery and pairing agent when its connection closes. Each page rebuild
     * releases its Devices, so Settings keeps one connection open for its whole life. */
    static GDBusConnection *system_bus;
    if (!system_bus)
        system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    d->bus = system_bus ? g_object_ref(system_bus) : NULL;
    if (page == POWER)
        power(d);
    else
        bluetooth(d);
    g_task_return_pointer(task, d, free_devices);
}

static gboolean adapter_switch(GtkSwitch *sw, gboolean value, gpointer data) {
    Devices *d = data;
    const char *path = g_object_get_data(G_OBJECT(sw), "adapter");
    fg_set_property(d->bus, "org.bluez", path, "org.bluez.Adapter1", "Powered", g_variant_new_boolean(value));
    return TRUE;
}
static void profile_changed(GtkComboBox *box, gpointer data) {
    Devices *d = data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (id)
        fg_set_property(d->bus, d->power_service, d->profile_path, d->profile_interface, "ActiveProfile",
                        g_variant_new_string(id));
}

/* Bluetooth: discovery, pairing, connection and removal through BlueZ. While Settings is
 * open it is the default pairing agent, so PINs and passkey confirmations appear here. */
static const char AGENT_PATH[] = "/org/stillo/Settings/BluetoothAgent";
static const char AGENT_XML[] =
    "<node><interface name='org.bluez.Agent1'>"
    "<method name='Release'/>"
    "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
    "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/>"
    "<arg type='q' direction='in'/></method>"
    "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
    "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='Cancel'/>"
    "</interface></node>";
static GtkWidget *agent_dialog;
static GDBusMethodInvocation *agent_pending;

static char *device_name(GDBusConnection *bus, const char *path) {
    GVariant *p = properties(bus, "org.bluez", path, "org.bluez.Device1");
    char *name = NULL;
    if (p) {
        if (!g_variant_lookup(p, "Alias", "s", &name))
            g_variant_lookup(p, "Address", "s", &name);
        g_variant_unref(p);
    }
    return name ? name : g_strdup("the device");
}
static void agent_close(void) {
    if (agent_dialog)
        gtk_widget_destroy(agent_dialog);
    agent_dialog = NULL;
}
static void agent_answer(GtkDialog *dialog, int response, gpointer data) {
    (void)data;
    GDBusMethodInvocation *call = agent_pending;
    agent_pending = NULL;
    const char *method = call ? g_dbus_method_invocation_get_method_name(call) : "";
    GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "entry");
    if (call && response != GTK_RESPONSE_ACCEPT)
        g_dbus_method_invocation_return_dbus_error(call, "org.bluez.Error.Rejected",
                                                   "Rejected in Stillo Settings");
    else if (call && g_str_equal(method, "RequestPinCode"))
        g_dbus_method_invocation_return_value(
            call, g_variant_new("(s)", gtk_entry_get_text(GTK_ENTRY(entry))));
    else if (call && g_str_equal(method, "RequestPasskey"))
        g_dbus_method_invocation_return_value(
            call, g_variant_new("(u)", (guint32)g_ascii_strtoull(gtk_entry_get_text(GTK_ENTRY(entry)),
                                                                 NULL, 10)));
    else if (call)
        g_dbus_method_invocation_return_value(call, NULL);
    agent_dialog = NULL;
    gtk_widget_destroy(GTK_WIDGET(dialog));
}
static void agent_ask(GDBusMethodInvocation *call, const char *text, const char *detail,
                      gboolean entry, const char *accept) {
    agent_close();
    if (agent_pending)
        g_dbus_method_invocation_return_dbus_error(agent_pending, "org.bluez.Error.Canceled",
                                                   "Superseded");
    agent_pending = call;
    agent_dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_OTHER, GTK_BUTTONS_NONE, "%s", text);
    gtk_window_set_title(GTK_WINDOW(agent_dialog), "Bluetooth pairing");
    if (detail)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(agent_dialog), "%s", detail);
    gtk_dialog_add_buttons(GTK_DIALOG(agent_dialog), "Cancel", GTK_RESPONSE_CANCEL, accept,
                           GTK_RESPONSE_ACCEPT, NULL);
    if (entry) {
        GtkWidget *e = gtk_entry_new();
        gtk_entry_set_activates_default(GTK_ENTRY(e), TRUE);
        atk_object_set_name(gtk_widget_get_accessible(e), "Code");
        gtk_box_pack_start(GTK_BOX(gtk_message_dialog_get_message_area(GTK_MESSAGE_DIALOG(agent_dialog))),
                           e, FALSE, FALSE, 0);
        g_object_set_data(G_OBJECT(agent_dialog), "entry", e);
    }
    gtk_dialog_set_default_response(GTK_DIALOG(agent_dialog), GTK_RESPONSE_ACCEPT);
    g_signal_connect(agent_dialog, "response", G_CALLBACK(agent_answer), NULL);
    gtk_widget_show_all(agent_dialog);
}
static void agent_method(GDBusConnection *bus, const char *sender, const char *path,
                         const char *interface, const char *method, GVariant *params,
                         GDBusMethodInvocation *call, gpointer data) {
    (void)sender;
    (void)path;
    (void)interface;
    (void)data;
    const char *device = NULL;
    if (g_variant_n_children(params))
        g_variant_get_child(params, 0, "&o", &device);
    g_autofree char *name = device ? device_name(bus, device) : NULL;
    g_autofree char *text = NULL;
    if (g_str_equal(method, "Release") || g_str_equal(method, "Cancel")) {
        if (agent_pending) {
            g_dbus_method_invocation_return_dbus_error(agent_pending, "org.bluez.Error.Canceled",
                                                       "Cancelled by the device");
            agent_pending = NULL;
        }
        agent_close();
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (g_str_equal(method, "RequestConfirmation")) {
        guint32 key;
        g_variant_get(params, "(&ou)", NULL, &key);
        text = g_strdup_printf("Does %s show the code %06u?", name, key);
        agent_ask(call, text, "Pair only if the codes match.", FALSE, "Pair");
    } else if (g_str_equal(method, "RequestPinCode") || g_str_equal(method, "RequestPasskey")) {
        text = g_strdup_printf("Enter the code for %s", name);
        agent_ask(call, text, "It is usually shown on the device or in its manual.", TRUE, "Pair");
    } else if (g_str_equal(method, "DisplayPinCode") || g_str_equal(method, "DisplayPasskey")) {
        g_autofree char *code = NULL;
        if (g_str_equal(method, "DisplayPinCode")) {
            const char *pin;
            g_variant_get(params, "(&o&s)", NULL, &pin);
            code = g_strdup(pin);
        } else {
            guint32 key;
            guint16 typed;
            g_variant_get(params, "(&ouq)", NULL, &key, &typed);
            code = g_strdup_printf("%06u", key);
        }
        text = g_strdup_printf("Type %s on %s", code, name);
        agent_close();
        agent_dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_DESTROY_WITH_PARENT,
                                              GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s", text);
        g_signal_connect(agent_dialog, "response", G_CALLBACK(gtk_widget_destroy), NULL);
        g_signal_connect(agent_dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), &agent_dialog);
        gtk_widget_show_all(agent_dialog);
        g_dbus_method_invocation_return_value(call, NULL);
    } else if (g_str_equal(method, "RequestAuthorization")) {
        text = g_strdup_printf("Allow %s to pair?", name);
        agent_ask(call, text, NULL, FALSE, "Allow");
    } else if (g_str_equal(method, "AuthorizeService")) {
        /* Profiles of a device the user paired are allowed, as other desktops do. */
        g_dbus_method_invocation_return_value(call, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error(call, "org.bluez.Error.Rejected", "Unsupported");
    }
}
static void register_agent(GDBusConnection *bus) {
    static guint registration;
    if (registration || !bus)
        return;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(AGENT_XML, NULL);
    static const GDBusInterfaceVTable vtable = {agent_method, NULL, NULL, {0}};
    registration = g_dbus_connection_register_object(bus, AGENT_PATH, info->interfaces[0], &vtable,
                                                     NULL, NULL, NULL);
    g_dbus_node_info_unref(info);
    GVariant *r = call(bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
                       g_variant_new("(os)", AGENT_PATH, "KeyboardDisplay"));
    if (r) {
        g_variant_unref(r);
        r = call(bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent",
                 g_variant_new("(o)", AGENT_PATH));
        if (r)
            g_variant_unref(r);
    }
}

typedef struct {
    GDBusConnection *bus;
    char *path, *name;
} BtAction;
static void bt_action_free(BtAction *a) {
    g_object_unref(a->bus);
    g_free(a->path);
    g_free(a->name);
    g_free(a);
}
static void bt_finish(BtAction *a, GError *error) {
    if (error && !g_dbus_error_is_remote_error(error))
        fg_error(error->message);
    else if (error) {
        g_autofree char *remote = g_dbus_error_get_remote_error(error);
        g_dbus_error_strip_remote_error(error);
        /* A cancelled or rejected pairing is the user's choice, not a failure. */
        if (!g_str_has_suffix(remote, ".Canceled") && !g_str_has_suffix(remote, ".AuthenticationCanceled") &&
            !g_str_has_suffix(remote, ".AuthenticationRejected")) {
            g_autofree char *message = g_strdup_printf("%s: %s", a->name, error->message);
            fg_error(message);
        }
    }
    g_clear_error(&error);
    bt_action_free(a);
    fg_refresh_later();
}
static void bt_done(GObject *source, GAsyncResult *res, gpointer data) {
    GError *error = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &error);
    if (r)
        g_variant_unref(r);
    bt_finish(data, error);
}
static void bt_paired(GObject *source, GAsyncResult *res, gpointer data) {
    BtAction *a = data;
    GError *error = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &error);
    if (!r) {
        agent_close();
        bt_finish(a, error); /* The device stays unpaired; the page shows it under Nearby. */
        return;
    }
    g_variant_unref(r);
    agent_close();
    /* Trust the device so it can reconnect, then connect its profiles. */
    g_dbus_connection_call(a->bus, "org.bluez", a->path, "org.freedesktop.DBus.Properties", "Set",
                           g_variant_new("(ssv)", "org.bluez.Device1", "Trusted", g_variant_new_boolean(TRUE)),
                           NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
    g_dbus_connection_call(a->bus, "org.bluez", a->path, "org.bluez.Device1", "Connect", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 30000, NULL, bt_done, a);
}
static BtAction *bt_action(Devices *d, BtDevice *b) {
    BtAction *a = g_new0(BtAction, 1);
    a->bus = g_object_ref(d->bus);
    a->path = g_strdup(b->path);
    a->name = g_strdup(b->name ? b->name : b->address);
    return a;
}
static void bt_clicked(GtkButton *button, gpointer data) {
    Devices *d = data;
    BtDevice *b = g_object_get_data(G_OBJECT(button), "device");
    const char *what = g_object_get_data(G_OBJECT(button), "action");
    gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
    BtAction *a = bt_action(d, b);
    if (g_str_equal(what, "pair")) {
        register_agent(d->bus);
        g_dbus_connection_call(d->bus, "org.bluez", b->path, "org.bluez.Device1", "Pair", NULL, NULL,
                               G_DBUS_CALL_FLAGS_NONE, 90000, NULL, bt_paired, a);
    } else if (g_str_equal(what, "remove")) {
        GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_OTHER,
                                                GTK_BUTTONS_NONE, "Remove %s?", a->name);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask),
                                                 "It has to be paired again before it can connect.");
        gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Remove",
                               GTK_RESPONSE_ACCEPT, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(gtk_dialog_get_widget_for_response(GTK_DIALOG(ask), GTK_RESPONSE_ACCEPT)), "destructive-action");
        gboolean yes = gtk_dialog_run(GTK_DIALOG(ask)) == GTK_RESPONSE_ACCEPT;
        gtk_widget_destroy(ask);
        if (!yes) {
            gtk_widget_set_sensitive(GTK_WIDGET(button), TRUE);
            bt_action_free(a);
            return;
        }
        g_dbus_connection_call(d->bus, "org.bluez", b->adapter, "org.bluez.Adapter1", "RemoveDevice",
                               g_variant_new("(o)", b->path), NULL, G_DBUS_CALL_FLAGS_NONE, 15000, NULL,
                               bt_done, a);
    } else {
        g_dbus_connection_call(d->bus, "org.bluez", b->path, "org.bluez.Device1",
                               b->connected ? "Disconnect" : "Connect", NULL, NULL,
                               G_DBUS_CALL_FLAGS_NONE, 30000, NULL, bt_done, a);
    }
}
static GtkWidget *bt_button(Devices *d, BtDevice *b, const char *label, const char *what) {
    GtkWidget *button = gtk_button_new_with_label(label);
    g_object_set_data(G_OBJECT(button), "device", b);
    g_object_set_data(G_OBJECT(button), "action", (gpointer)what);
    g_signal_connect(button, "clicked", G_CALLBACK(bt_clicked), d);
    return button;
}
/* Discovery belongs to this connection and stops when Settings closes. The page searches while it is shown,
 * as macOS lists nearby devices whenever Bluetooth settings are open. */
static struct {
    GDBusConnection *bus;
    char *adapter;
} searching;

static void stop_search(void) {
    if (searching.bus && searching.adapter)
        g_dbus_connection_call(searching.bus, "org.bluez", searching.adapter, "org.bluez.Adapter1", "StopDiscovery",
                               NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
    g_clear_object(&searching.bus);
    g_clear_pointer(&searching.adapter, g_free);
}

static void start_search(Devices *d, Adapter *a) {
    if (searching.adapter || a->discovering || !d->bus)
        return;
    searching.bus = g_object_ref(d->bus);
    searching.adapter = g_strdup(a->path);
    g_dbus_connection_call(d->bus, "org.bluez", a->path, "org.bluez.Adapter1", "StartDiscovery", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 10000, NULL, NULL, NULL);
    fg_on_leave(stop_search);
}

static const char *device_icon(const BtDevice *b) {
    const char *icon = b->icon ? b->icon : "";
    if (g_str_has_prefix(icon, "audio-headset"))
        return "audio-headset-symbolic";
    if (g_str_has_prefix(icon, "audio") || g_str_has_prefix(icon, "multimedia"))
        return "audio-headphones-symbolic";
    if (g_str_has_prefix(icon, "input-gaming"))
        return "input-gaming-symbolic";
    if (g_str_has_prefix(icon, "input-mouse"))
        return "input-mouse-symbolic";
    if (g_str_has_prefix(icon, "input-keyboard"))
        return "input-keyboard-symbolic";
    if (g_str_has_prefix(icon, "input-tablet"))
        return "input-tablet-symbolic";
    if (g_str_has_prefix(icon, "phone"))
        return "phone-symbolic";
    if (g_str_has_prefix(icon, "computer"))
        return "computer-symbolic";
    return "bluetooth-active-symbolic";
}

/* The ⋯ menu of a paired device: the actions a click on the row does not do. */
static void menu_action(GtkMenuItem *item, gpointer data) {
    gtk_button_clicked(GTK_BUTTON(data));
    (void)item;
}
static void more_clicked(GtkButton *button, gpointer data) {
    (void)data;
    GtkWidget *menu = gtk_menu_new();
    GtkWidget **targets = g_object_get_data(G_OBJECT(button), "targets");
    for (int i = 0; targets[i]; i++) {
        GtkWidget *item = gtk_menu_item_new_with_label(gtk_button_get_label(GTK_BUTTON(targets[i])));
        g_signal_connect(item, "activate", G_CALLBACK(menu_action), targets[i]);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(button), NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(button), GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, NULL);
}
static void free_targets(gpointer data) {
    GtkWidget **targets = data;
    for (int i = 0; targets[i]; i++)
        g_object_unref(targets[i]);
    g_free(targets);
}

static void bluetooth_page(GtkWidget *slot, Devices *d) {
    GtkWidget *card = fg_group(slot, "Bluetooth");
    if (!d->bluez_available) {
        fg_icon_row(card, fg_tile("bluetooth-active-symbolic", NULL), "Bluetooth service is unavailable", NULL, NULL, FALSE);
        return;
    }
    if (!d->adapters->len)
        fg_icon_row(card, fg_tile("bluetooth-active-symbolic", NULL), "No Bluetooth adapter detected",
                    "Connect a Bluetooth adapter to enable pairing.", NULL, FALSE);
    gboolean any_on = FALSE;
    for (guint i = 0; i < d->adapters->len; ++i) {
        Adapter *a = g_ptr_array_index(d->adapters, i);
        GtkWidget *sw = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(sw), a->powered);
        g_object_set_data(G_OBJECT(sw), "adapter", a->path);
        g_signal_connect(sw, "state-set", G_CALLBACK(adapter_switch), d);
        const char *title = d->adapters->len > 1 && a->name ? a->name : "Bluetooth";
        atk_object_set_name(gtk_widget_get_accessible(sw), title);
        g_autofree char *detail = a->powered ? g_strdup_printf("Now discoverable as “%s”", a->name ? a->name : "this computer")
                                             : g_strdup("Off");
        fg_icon_row(card, fg_tile("bluetooth-active-symbolic", "blue"), title, detail, sw, FALSE);
        if (!a->powered)
            continue;
        any_on = TRUE;
        start_search(d, a);
    }
    if (!any_on)
        return;
    register_agent(d->bus);
    GtkWidget *paired = NULL, *nearby = NULL;
    for (guint i = 0; i < d->bt_devices->len; ++i) {
        BtDevice *b = g_ptr_array_index(d->bt_devices, i);
        const char *name = b->name ? b->name : b->address;
        if (b->paired) {
            if (!paired)
                paired = fg_group(slot, "My devices");
            GString *detail = g_string_new(b->connected ? "Connected" : "Not connected");
            if (b->battery >= 0)
                g_string_append_printf(detail, " · %d%% battery", b->battery);
            /* Hidden buttons do the work; the row and the ⋯ menu press them. */
            GtkWidget *toggle = bt_button(d, b, b->connected ? "Disconnect" : "Connect", "connect");
            GtkWidget *remove = bt_button(d, b, "Remove…", "remove");
            GtkWidget **targets = g_new0(GtkWidget *, 3);
            targets[0] = g_object_ref_sink(toggle);
            targets[1] = g_object_ref_sink(remove);
            GtkWidget *more = gtk_button_new_from_icon_name("view-more-symbolic", GTK_ICON_SIZE_MENU);
            gtk_button_set_relief(GTK_BUTTON(more), GTK_RELIEF_NONE);
            g_autofree char *spoken = g_strdup_printf("Options for %s", name);
            atk_object_set_name(gtk_widget_get_accessible(more), spoken);
            gtk_widget_set_tooltip_text(more, "Options");
            g_object_set_data_full(G_OBJECT(more), "targets", targets, free_targets);
            g_signal_connect(more, "clicked", G_CALLBACK(more_clicked), NULL);
            GtkWidget *row = fg_icon_row(paired, fg_tile(device_icon(b), b->connected ? "active" : NULL), name, detail->str,
                                         more, TRUE);
            g_string_free(detail, TRUE);
            g_object_set_data(G_OBJECT(row), "device", b);
            g_object_set_data(G_OBJECT(row), "action", (gpointer) "connect");
            g_signal_connect(row, "clicked", G_CALLBACK(bt_clicked), d);
            g_autofree char *verb = g_strdup_printf("%s %s", b->connected ? "Disconnect" : "Connect", name);
            atk_object_set_name(gtk_widget_get_accessible(row), verb);
        } else if (!b->named) {
            continue; /* devices that only announce an address mean nothing to choose from */
        } else {
            if (!nearby)
                nearby = fg_group(slot, "Nearby devices");
            GtkWidget *row = fg_icon_row(nearby, fg_tile(device_icon(b), NULL), name, "Click to pair", NULL, TRUE);
            g_object_set_data(G_OBJECT(row), "device", b);
            g_object_set_data(G_OBJECT(row), "action", (gpointer) "pair");
            g_signal_connect(row, "clicked", G_CALLBACK(bt_clicked), d);
            g_autofree char *verb = g_strdup_printf("Pair %s", name);
            atk_object_set_name(gtk_widget_get_accessible(row), verb);
        }
    }
    if (!nearby) {
        nearby = fg_group(slot, "Nearby devices");
        GtkWidget *spinner = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spinner));
        fg_row(nearby, "Searching…", "Put the device in pairing mode to see it here.", spinner);
    }
}
static gboolean watch_device_bus_once(GDBusConnection *bus);
static void loaded(GObject *source, GAsyncResult *res, gpointer user) {
    (void)source;
    GWeakRef *ref = user;
    GtkWidget *slot = g_weak_ref_get(ref);
    g_weak_ref_clear(ref);
    g_free(ref);
    if (!slot)
        return;
    Devices *d = g_task_propagate_pointer(G_TASK(res), NULL);
    g_object_set_data_full(G_OBJECT(slot), "devices", d, free_devices);
    GList *children = gtk_container_get_children(GTK_CONTAINER(slot));
    for (GList *p = children; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(children);
    Page page = GPOINTER_TO_INT(g_task_get_task_data(G_TASK(res)));
    if (d->bus)
        watch_device_bus_once(d->bus);
    if (page == BLUETOOTH)
        bluetooth_page(slot, d);
    else {
        GtkWidget *card = fg_group(slot, "Power supply");
        fg_row(card, "Power source", d->power_source ? d->power_source : "Unavailable", NULL);
        if (d->battery)
            fg_row(card, "Battery charge", d->battery, NULL);
        if (d->profiles->len) {
            GtkWidget *modes = gtk_combo_box_text_new();
            for (guint i = 0; i < d->profiles->len; ++i) {
                const char *id = g_ptr_array_index(d->profiles, i);
                const char *name = g_str_equal(id, "power-saver")   ? "Power saver"
                                   : g_str_equal(id, "balanced")    ? "Balanced"
                                   : g_str_equal(id, "performance") ? "Performance"
                                                                    : id;
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(modes), id, name);
            }
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(modes), d->profile);
            g_signal_connect(modes, "changed", G_CALLBACK(profile_changed), d);
            fg_row(fg_group(slot, "Performance"), "Power profile", NULL, modes);
        }
    }
    gtk_widget_show_all(slot);
    g_object_unref(slot);
}
static void bus_changed(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                        const char *signal, GVariant *params, gpointer data) {
    (void)bus;
    (void)sender;
    (void)path;
    (void)interface;
    if (g_str_equal(signal, "PropertiesChanged") && g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv}as)"))) {
        /* Signal strength updates arrive continuously during discovery. */
        g_autoptr(GVariant) changed = g_variant_get_child_value(params, 1);
        GVariantIter it;
        const char *key;
        gboolean relevant = FALSE;
        g_variant_iter_init(&it, changed);
        while (g_variant_iter_next(&it, "{&sv}", &key, NULL))
            relevant |= !g_str_equal(key, "RSSI") && !g_str_equal(key, "TxPower") &&
                        !g_str_equal(key, "ManufacturerData") && !g_str_equal(key, "ServiceData");
        if (!relevant)
            return;
    }
    if (fg_settings_page == (Page)GPOINTER_TO_INT(data))
        fg_refresh_later();
}
static gboolean watch_device_bus_once(GDBusConnection *bus) {
    if (g_object_get_data(G_OBJECT(bus), "fg-settings-subscribed"))
        return TRUE;
    g_object_set_data(G_OBJECT(bus), "fg-settings-subscribed", GINT_TO_POINTER(1));
    struct {
        const char *svc;
        Page page;
    } services[] = {{"org.bluez", BLUETOOTH},
                    {"org.freedesktop.UPower", POWER},
                    {"org.freedesktop.UPower.PowerProfiles", POWER},
                    {"net.hadess.PowerProfiles", POWER}};
    for (guint i = 0; i < G_N_ELEMENTS(services); i++)
        g_dbus_connection_signal_subscribe(bus, services[i].svc, NULL, NULL, NULL, NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, bus_changed,
                                           GINT_TO_POINTER(services[i].page), NULL);
    return TRUE;
}
void fg_devices_page(GtkWidget *body, Page page) {
    GtkWidget *slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 19);
    gtk_box_pack_start(GTK_BOX(body), slot, FALSE, FALSE, 0);
    GtkWidget *loading = gtk_spinner_new();
    gtk_spinner_start(GTK_SPINNER(loading));
    gtk_box_pack_start(GTK_BOX(slot), loading, FALSE, FALSE, 0);
    GWeakRef *ref = g_new(GWeakRef, 1);
    g_weak_ref_init(ref, slot);
    GTask *task = g_task_new(NULL, NULL, loaded, ref);
    g_task_set_task_data(task, GINT_TO_POINTER(page), NULL);
    g_task_run_in_thread(task, collect);
    g_object_unref(task);
}
