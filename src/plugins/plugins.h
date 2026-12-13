#ifndef STILLO_PLUGINS_H
#define STILLO_PLUGINS_H
#include <gio/gio.h>

/* In-process side of the plugin host (src/plugins/supervisor.c), used by the shell. */

typedef struct {
    const char *plugin;   /* plugin ID, also the D-Bus name it owns */
    const char *action;   /* action ID from a [Shortcut <action>] group */
    const char *name;     /* localized label */
    const char *binding;  /* suggested accelerator, may be empty */
} FgPluginShortcut;

void fg_plugins_init(void);
/* IDs of running plugins whose manifest lists this capability in Provides=. Free with g_strfreev. */
char **fg_plugins_providers(const char *capability);
/* Record a provider fault (timeout, bad reply) so Settings can show it; NULL clears it. */
void fg_plugins_report(const char *id, const char *capability, const char *message);
/* Shortcuts declared by enabled plugins. The array and strings stay valid until the next Changed. */
GPtrArray *fg_plugins_shortcuts(void);
/* Whether the plugin's manifest lists the capability, running or not. */
gboolean fg_plugins_offers(const char *id, const char *capability);
/* The running plugin whose process (or an ancestor of it) is pid, or NULL. Free with g_free. */
char *fg_plugins_for_pid(guint32 pid);
/* Called whenever the catalog, running state or diagnostics change. */
void fg_plugins_watch(void (*callback)(gpointer), gpointer data);

/* The v1 interfaces a plugin exports (src/plugins/api.c). Plugins written for Fagran export them under
 * org.fagran names; fg_plugin_call() finds out which names a plugin uses and remembers it. */
typedef enum { FG_PLUGIN_SEARCH, FG_PLUGIN_QUICK_SETTINGS, FG_PLUGIN_SHORTCUTS, FG_PLUGIN_DESKTOP_WIDGETS } FgPluginApi;
void fg_plugin_call(GDBusConnection *bus, const char *plugin, FgPluginApi api, const char *method,
                    GVariant *params, const GVariantType *reply, GDBusCallFlags flags, int timeout,
                    GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
GVariant *fg_plugin_call_finish(GAsyncResult *result, GError **error);
const char *fg_plugin_api_path(FgPluginApi api, gboolean legacy);
const char *fg_plugin_api_interface(FgPluginApi api, gboolean legacy);
gboolean fg_plugin_api_legacy(const char *plugin, FgPluginApi api);

#endif
