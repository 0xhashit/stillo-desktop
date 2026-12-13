/* Calls from the shell into a plugin's v1 interfaces. Plugin API v1 was released while the desktop was
 * called Fagran, so a plugin may export org.fagran.SearchProvider1 at /org/fagran/SearchProvider instead of
 * the org.stillo names. A call goes to the names the plugin answered to last; when the plugin does not know
 * the method, object or interface, it is retried once under the other names, which are remembered only when
 * that answer succeeds (an optional method such as GetMenu is missing under both). */
#include <gio/gio.h>
#include "plugins.h"

static const struct {
    const char *path, *iface, *legacy_path, *legacy_iface;
} APIS[] = {
    [FG_PLUGIN_SEARCH] = {"/org/stillo/SearchProvider", "org.stillo.SearchProvider1",
                          "/org/fagran/SearchProvider", "org.fagran.SearchProvider1"},
    [FG_PLUGIN_QUICK_SETTINGS] = {"/org/stillo/QuickSettings", "org.stillo.QuickSettings1",
                                  "/org/fagran/QuickSettings", "org.fagran.QuickSettings1"},
    [FG_PLUGIN_SHORTCUTS] = {"/org/stillo/Shortcuts", "org.stillo.Shortcuts1",
                             "/org/fagran/Shortcuts", "org.fagran.Shortcuts1"},
    /* Added after the rename, so the legacy names repeat the Stillo ones. */
    [FG_PLUGIN_DESKTOP_WIDGETS] = {"/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1",
                                   "/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1"},
};

static GHashTable *legacy; /* "<plugin>\n<api>" of plugins that answer under the Fagran names */

typedef struct {
    GDBusConnection *bus;
    char *plugin, *method, *key;
    FgPluginApi api;
    GVariant *params;
    GVariantType *reply;
    GDBusCallFlags flags;
    int timeout;
    gboolean retried;
    GError *first; /* the error under the names tried first */
} Call;

static void call_free(gpointer data) {
    Call *c = data;
    g_object_unref(c->bus);
    g_free(c->plugin); g_free(c->method); g_free(c->key);
    if (c->params) g_variant_unref(c->params);
    if (c->reply) g_variant_type_free(c->reply);
    if (c->first) g_error_free(c->first);
    g_free(c);
}

gboolean fg_plugin_api_legacy(const char *plugin, FgPluginApi api) {
    if (!legacy || !plugin) return FALSE;
    g_autofree char *key = g_strdup_printf("%s\n%d", plugin, api);
    return g_hash_table_contains(legacy, key);
}

const char *fg_plugin_api_path(FgPluginApi api, gboolean old) {
    return old ? APIS[api].legacy_path : APIS[api].path;
}

const char *fg_plugin_api_interface(FgPluginApi api, gboolean old) {
    return old ? APIS[api].legacy_iface : APIS[api].iface;
}

static gboolean unknown(const GError *error) {
    return g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
           g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
           g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE);
}

static void send(GTask *task);

static void remember(Call *c) {
    if (!legacy) legacy = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (!g_hash_table_remove(legacy, c->key)) g_hash_table_add(legacy, g_strdup(c->key));
}

static void answered(GObject *source, GAsyncResult *result, gpointer data) {
    GTask *task = data;
    Call *c = g_task_get_task_data(task);
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply && !c->retried && unknown(error)) {
        c->retried = TRUE;
        c->first = error;
        send(task);
        return;
    }
    if (reply && c->retried) remember(c);
    if (reply) g_task_return_pointer(task, reply, (GDestroyNotify)g_variant_unref);
    else if (c->retried && c->first) {
        g_error_free(error);
        g_task_return_error(task, g_steal_pointer(&c->first));
    } else g_task_return_error(task, error);
    g_object_unref(task);
}

static void send(GTask *task) {
    Call *c = g_task_get_task_data(task);
    gboolean old = fg_plugin_api_legacy(c->plugin, c->api) != c->retried;
    g_dbus_connection_call(c->bus, c->plugin, fg_plugin_api_path(c->api, old), fg_plugin_api_interface(c->api, old),
                           c->method, c->params ? g_variant_ref(c->params) : NULL, c->reply, c->flags, c->timeout,
                           g_task_get_cancellable(task), answered, task);
}

void fg_plugin_call(GDBusConnection *bus, const char *plugin, FgPluginApi api, const char *method,
                    GVariant *params, const GVariantType *reply, GDBusCallFlags flags, int timeout,
                    GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
    GTask *task = g_task_new(bus, cancel, callback, data);
    Call *c = g_new0(Call, 1);
    c->bus = g_object_ref(bus);
    c->plugin = g_strdup(plugin);
    c->method = g_strdup(method);
    c->key = g_strdup_printf("%s\n%d", plugin, api);
    c->api = api;
    c->params = params ? g_variant_ref_sink(params) : NULL;
    c->reply = reply ? g_variant_type_copy(reply) : NULL;
    c->flags = flags;
    c->timeout = timeout;
    g_task_set_task_data(task, c, call_free);
    send(task);
}

GVariant *fg_plugin_call_finish(GAsyncResult *result, GError **error) {
    return g_task_propagate_pointer(G_TASK(result), error);
}
