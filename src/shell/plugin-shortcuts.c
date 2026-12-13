/* Keyboard shortcuts declared by plugins. A manifest group such as
 *   [Shortcut say-hello]
 *   Name=Say hello
 *   Binding=<Super><Shift>h
 * asks for a shortcut. The shell publishes the active set in org.stillo.desktop.keybindings plugin-shortcuts,
 * where the window manager or compositor grabs it next to the built-in shortcuts and announces presses with
 * org.stillo.Shell.PluginShortcut. The plugin owns its ID on the session bus and exports
 * org.stillo.Shortcuts1 at /org/stillo/Shortcuts (or the org.fagran names, see src/plugins/api.c):
 *   Activate(s action, u timestamp) */
#include "shell.h"
#include <string.h>
#include "../plugins/plugins.h"


static GSettings *keys;
static GDBusConnection *bus;

static void publish(gpointer data) {
    (void)data;
    if (!keys) return;
    g_autoptr(GVariant) overrides = g_settings_get_value(keys, "plugin-shortcut-overrides");
    GVariantDict chosen;
    g_variant_dict_init(&chosen, overrides);
    GVariantBuilder active;
    g_variant_builder_init(&active, G_VARIANT_TYPE("a{ss}"));
    g_autoptr(GPtrArray) taken = g_ptr_array_new(); /* keyval, modifiers of each published binding */
    GPtrArray *declared = fg_plugins_shortcuts();
    for (guint n = 0; n < declared->len; n++) {
        const FgPluginShortcut *s = g_ptr_array_index(declared, n);
        g_autofree char *key = g_strdup_printf("%s/%s", s->plugin, s->action);
        const char *binding = s->binding;
        g_autoptr(GVariant) mine = g_variant_dict_lookup_value(&chosen, key, G_VARIANT_TYPE_STRING);
        if (mine) binding = g_variant_get_string(mine, NULL);
        if (!binding || !*binding) continue;
        g_variant_builder_add(&active, "{ss}", key, binding);
        guint keyval = 0;
        GdkModifierType mods = 0;
        gtk_accelerator_parse(binding, &keyval, &mods);
        g_ptr_array_add(taken, GUINT_TO_POINTER(keyval));
        g_ptr_array_add(taken, GUINT_TO_POINTER((guint)mods));
    }
    g_variant_dict_clear(&chosen);
    /* The media keys come last: a plugin that binds one of them keeps it. */
    fg_media_keys_publish(&active, taken);
    GVariant *next = g_variant_ref_sink(g_variant_builder_end(&active));
    g_autoptr(GVariant) current = g_settings_get_value(keys, "plugin-shortcuts");
    if (!g_variant_equal(current, next)) g_settings_set_value(keys, "plugin-shortcuts", next);
    g_variant_unref(next);
}

static void activated(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    char *plugin = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    if (reply) {
        g_variant_unref(reply);
        fg_plugins_report(plugin, "shortcuts", NULL);
    } else {
        fg_plugins_report(plugin, "shortcuts", error->message);
        g_error_free(error);
    }
    g_free(plugin);
}

static void pressed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                    const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *key;
    g_variant_get(params, "(&s)", &key);
    if (g_str_has_prefix(key, fg_media_keys_prefix())) {
        fg_media_keys_press(key + strlen(fg_media_keys_prefix()));
        return;
    }
    const char *slash = strchr(key, '/');
    if (!slash) return;
    g_autofree char *plugin = g_strndup(key, (gsize)(slash - key));
    char **running = fg_plugins_providers("shortcuts");
    gboolean live = g_strv_contains((const char *const *)running, plugin);
    g_strfreev(running);
    if (!live) return;
    fg_plugin_call(bus, plugin, FG_PLUGIN_SHORTCUTS, "Activate",
        g_variant_new("(su)", slash + 1, (guint32)(g_get_monotonic_time() / 1000)), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, activated, g_strdup(plugin));
}

static void overrides_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key;
    publish(data);
}

void fg_plugin_shortcuts_init(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source,
        "org.stillo.desktop.keybindings", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "plugin-shortcuts") ||
        !g_settings_schema_has_key(schema, "plugin-shortcut-overrides")) return;
    keys = g_settings_new_full(schema, NULL, NULL);
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    fg_media_keys_init(bus);
    if (bus) g_dbus_connection_signal_subscribe(bus, NULL, "org.stillo.Shell", "PluginShortcut", "/org/stillo/Shell",
                                                NULL, G_DBUS_SIGNAL_FLAGS_NONE, pressed, NULL, NULL);
    g_signal_connect(keys, "changed::plugin-shortcut-overrides", G_CALLBACK(overrides_changed), NULL);
    fg_plugins_watch(publish, NULL);
    publish(NULL);
}
