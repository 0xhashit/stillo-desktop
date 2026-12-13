/* The phone client (src/shell/phone.c) against a stand-in for Valent that exports what Valent exports: an
 * ObjectManager at /ca/andyholmes/Valent and, per device, the ca.andyholmes.Valent.Device properties and an
 * org.gtk.Actions group with "<plugin>.<action>" names. Run under dbus-run-session. */
#include "phone.h"

#include <string.h>

static GDBusConnection *service;
static GSimpleActionGroup *actions;
static guint state = FG_PHONE_CONNECTED | FG_PHONE_PAIRED;
static char **sent_uris;
static int rings, changes;
static GMainLoop *loop;

#define DEVICE_PATH FG_PHONE_PATH "/Device/abc123"

static GVariant *device_props(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "Id", g_variant_new_string("abc123"));
    g_variant_builder_add(&b, "{sv}", "Name", g_variant_new_string("Lab Phone"));
    g_variant_builder_add(&b, "{sv}", "IconName", g_variant_new_string("phone-symbolic"));
    g_variant_builder_add(&b, "{sv}", "State", g_variant_new_uint32(state));
    return g_variant_builder_end(&b);
}

static void manager_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                         const char *method, GVariant *params, GDBusMethodInvocation *call, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    if (g_strcmp0(method, "GetManagedObjects") != 0) {
        g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.UnknownMethod", method);
        return;
    }
    GVariantBuilder objects, ifaces;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&ifaces, "{s@a{sv}}", "ca.andyholmes.Valent.Device", device_props());
    g_variant_builder_add(&objects, "{oa{sa{sv}}}", DEVICE_PATH, &ifaces);
    g_dbus_method_invocation_return_value(call, g_variant_new("(a{oa{sa{sv}}})", &objects));
}

static void uris_action(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)action; (void)data;
    g_strfreev(sent_uris);
    sent_uris = g_variant_dup_strv(parameter, NULL);
    g_main_loop_quit(loop);
}

static void ring_action(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)action; (void)parameter; (void)data;
    rings++;
    g_main_loop_quit(loop);
}

static GVariant *battery(double level, gboolean charging) {
    GVariantDict d;
    g_variant_dict_init(&d, NULL);
    g_variant_dict_insert(&d, "charging", "b", charging);
    g_variant_dict_insert(&d, "percentage", "d", level);
    g_variant_dict_insert(&d, "icon-name", "s", "battery-good-symbolic");
    g_variant_dict_insert(&d, "is-present", "b", TRUE);
    return g_variant_dict_end(&d);
}

static void changed(gpointer data) {
    (void)data;
    changes++;
    if (loop) g_main_loop_quit(loop);
}

static gboolean timeout(gpointer data) {
    (void)data;
    g_error("timed out waiting for the phone client");
    return G_SOURCE_REMOVE;
}

static void spin(void) {
    guint id = g_timeout_add_seconds(5, timeout, NULL);
    g_main_loop_run(loop);
    g_source_remove(id);
}

static const FgPhone *wait_for(gboolean (*ok)(const FgPhone *)) {
    for (int i = 0; i < 20; i++) {
        const FgPhone *p = fg_phone_primary();
        if (p && ok(p)) return p;
        spin();
    }
    g_error("the expected phone state never arrived");
}

static gboolean has_battery(const FgPhone *p) { return p->battery == 76 && p->charging; }
static gboolean battery_updated(const FgPhone *p) { return p->battery == 41 && !p->charging; }
static gboolean disconnected(const FgPhone *p) { return !(p->state & FG_PHONE_CONNECTED); }

int main(void) {
    loop = g_main_loop_new(NULL, FALSE);
    g_autofree char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_assert_nonnull(address);
    service = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
        NULL);
    g_assert_nonnull(service);

    /* Nothing runs yet: the client reports no service and no phone. */
    fg_phone_watch(changed, NULL);
    spin();
    g_assert_false(fg_phone_running());
    g_assert_null(fg_phone_primary());

    static const char manager_xml[] =
        "<node><interface name='org.freedesktop.DBus.ObjectManager'>"
        "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
        "</interface></node>";
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(manager_xml, NULL);
    static const GDBusInterfaceVTable vtable = {manager_call, NULL, NULL, {0}};
    g_assert_cmpuint(g_dbus_connection_register_object(service, FG_PHONE_PATH, info->interfaces[0], &vtable, NULL,
                                                       NULL, NULL), >, 0);
    actions = g_simple_action_group_new();
    GActionEntry entries[] = {
        {"share.uris", uris_action, "as", NULL, NULL, {0}},
        {"findmyphone.ring", ring_action, NULL, NULL, NULL, {0}},
    };
    g_action_map_add_action_entries(G_ACTION_MAP(actions), entries, G_N_ELEMENTS(entries), NULL);
    GSimpleAction *state_action = g_simple_action_new_stateful("battery.state", NULL, battery(76, TRUE));
    g_action_map_add_action(G_ACTION_MAP(actions), G_ACTION(state_action));
    g_assert_cmpuint(g_dbus_connection_export_action_group(service, DEVICE_PATH, G_ACTION_GROUP(actions), NULL), >, 0);
    GVariant *owned = g_dbus_connection_call_sync(service, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", FG_PHONE_SERVICE, 4), NULL,
        G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    g_assert_nonnull(owned);
    g_variant_unref(owned);

    /* The name appearing makes the client read the device and its actions. */
    const FgPhone *p = wait_for(has_battery);
    g_assert_true(fg_phone_running());
    g_assert_cmpstr(p->name, ==, "Lab Phone");
    g_assert_cmpstr(p->id, ==, "abc123");
    g_assert_true(fg_phone_can(p, "share.uris"));
    g_assert_true(fg_phone_can(p, "findmyphone.ring"));
    g_assert_false(fg_phone_can(p, "clipboard.push"));
    g_autofree char *text = fg_phone_battery_text(p);
    g_assert_cmpstr(text, ==, "76% · Charging");
    g_autofree char *status = fg_phone_status_text(p);
    g_assert_cmpstr(status, ==, "Connected · 76% battery, charging");

    /* Sending files and ringing press Valent's actions with the right parameters. */
    const char *uris[] = {"file:///tmp/a%20b.txt", "file:///tmp/c.png", NULL};
    fg_phone_send_uris(p, uris);
    spin();
    while (!sent_uris) spin();
    g_assert_cmpuint(g_strv_length(sent_uris), ==, 2);
    g_assert_cmpstr(sent_uris[0], ==, uris[0]);
    g_assert_cmpstr(sent_uris[1], ==, uris[1]);
    fg_phone_activate(fg_phone_primary(), "findmyphone.ring", NULL);
    while (!rings) spin();

    /* A new battery state arrives as an org.gtk.Actions change. */
    g_simple_action_set_state(state_action, battery(41, FALSE));
    wait_for(battery_updated);

    /* A device change arrives as a signal from Valent; the client reads everything again. */
    state = FG_PHONE_PAIRED;
    g_dbus_connection_emit_signal(service, NULL, DEVICE_PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "ca.andyholmes.Valent.Device", NULL, NULL), NULL);
    p = wait_for(disconnected);
    g_autofree char *gone = fg_phone_status_text(p);
    g_assert_cmpstr(gone, ==, "Not connected");

    /* Valent quitting empties the list. */
    g_dbus_connection_close_sync(service, NULL, NULL);
    while (fg_phone_running()) spin();
    g_assert_null(fg_phone_primary());
    g_print("phone client: ok (%d refreshes)\n", changes);
    return 0;
}
