/* The shell reaches plugins under the org.stillo names and, for plugins written for Fagran, under the
 * org.fagran names (src/plugins/api.c). Run inside dbus-run-session. */
#include <gio/gio.h>
#include "../src/plugins/plugins.h"

static GMainLoop *loop;
static GVariant *answer;
static GError *failure;

static void method(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
                   GVariant *params, GDBusMethodInvocation *call, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)params;
    if (g_str_equal(name, "GetResults")) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(ssss)"));
        g_variant_builder_add(&b, "(ssss)", "id", data, "", "");
        g_dbus_method_invocation_return_value(call, g_variant_new("(a(ssss))", &b));
    } else g_dbus_method_invocation_return_value(call, g_variant_new("(a(sssb))", NULL));
}

static void export(GDBusConnection *bus, const char *name, gboolean old, const char *title) {
    g_autofree char *xml = g_strdup_printf(
        "<node><interface name='%s'><method name='GetResults'><arg type='as' direction='in'/>"
        "<arg type='a(ssss)' direction='out'/></method></interface></node>",
        fg_plugin_api_interface(FG_PLUGIN_SEARCH, old));
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(xml, NULL);
    static const GDBusInterfaceVTable vt = {.method_call = method};
    g_assert_cmpuint(g_dbus_connection_register_object(bus, fg_plugin_api_path(FG_PLUGIN_SEARCH, old),
                                                       info->interfaces[0], &vt, (gpointer)title, NULL, NULL), >, 0);
    g_autoptr(GVariant) owned = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", name, 4), NULL, 0, -1, NULL, NULL);
    g_assert_nonnull(owned);
}

static void done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    g_clear_pointer(&answer, g_variant_unref);
    g_clear_error(&failure);
    answer = fg_plugin_call_finish(result, &failure);
    g_main_loop_quit(loop);
}

static void call(GDBusConnection *bus, const char *plugin, const char *method_name, const GVariantType *reply) {
    GVariant *params = g_str_equal(method_name, "GetResults") ? g_variant_new("(^as)", (char *[]){"x", NULL}) : NULL;
    fg_plugin_call(bus, plugin, FG_PLUGIN_SEARCH, method_name, params, reply, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000,
                   NULL, done, NULL);
    g_main_loop_run(loop);
}

static char *title(void) {
    g_assert_no_error(failure);
    GVariantIter *iter;
    const char *id, *text, *d, *i;
    g_variant_get(answer, "(a(ssss))", &iter);
    g_assert_true(g_variant_iter_next(iter, "(&s&s&s&s)", &id, &text, &d, &i));
    char *copy = g_strdup(text);
    g_variant_iter_free(iter);
    return copy;
}

int main(void) {
    loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GDBusConnection) shell = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autofree char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    g_autoptr(GDBusConnection) fresh = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    g_autoptr(GDBusConnection) released = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    export(fresh, "org.example.New", FALSE, "new");
    export(released, "org.example.Old", TRUE, "old");

    call(shell, "org.example.New", "GetResults", G_VARIANT_TYPE("(a(ssss))"));
    g_autofree char *a = title();
    g_assert_cmpstr(a, ==, "new");
    g_assert_false(fg_plugin_api_legacy("org.example.New", FG_PLUGIN_SEARCH));

    call(shell, "org.example.Old", "GetResults", G_VARIANT_TYPE("(a(ssss))"));
    g_autofree char *b = title();
    g_assert_cmpstr(b, ==, "old");
    g_assert_true(fg_plugin_api_legacy("org.example.Old", FG_PLUGIN_SEARCH));
    /* Remembered: the next call goes straight to the old names and still works. */
    call(shell, "org.example.Old", "GetResults", G_VARIANT_TYPE("(a(ssss))"));
    g_autofree char *c = title();
    g_assert_cmpstr(c, ==, "old");

    /* An optional method missing under both names fails with the first error and changes nothing. */
    call(shell, "org.example.New", "Missing", NULL);
    g_assert_null(answer);
    g_assert_nonnull(failure);
    g_assert_false(fg_plugin_api_legacy("org.example.New", FG_PLUGIN_SEARCH));
    g_clear_error(&failure);
    g_print("plugin API names: ok\n");
    return 0;
}
