/* Quick settings from plugins. A plugin that lists `quick-settings` in Provides= owns its plugin ID on the
 * session bus and exports org.stillo.QuickSettings1 at /org/stillo/QuickSettings (or the org.fagran names, see
 * src/plugins/api.c):
 *   GetItems() -> a(sssb)   item ID, label, icon name, active
 *   SetActive(s item, b active)
 *   signal ItemsChanged()
 * Optional, additive members give an item a submenu in the status panel:
 *   GetMenu(s item) -> (s subtitle, a(sssb) entries)   entry ID, label, icon name, checked
 *   ActivateEntry(s item, s entry)
 * A plugin without them keeps working: its item is a plain pill. The status panel shows every item as a pill
 * among the built-in ones. */
#include "shell.h"
#include "../plugins/plugins.h"

#define DEADLINE_MS 600

static GDBusConnection *bus;
static GHashTable *items;      /* provider -> GPtrArray of FgQuickItem */
static GPtrArray *flat;        /* every item, providers in name order */
static GCancellable *refreshing;
static void (*notify)(void);

static void entry_free(gpointer data) {
    FgQuickEntry *e = data;
    g_free(e->id); g_free(e->label); g_free(e->icon); g_free(e);
}

static void item_free(gpointer data) {
    FgQuickItem *t = data;
    g_free(t->provider); g_free(t->id); g_free(t->label); g_free(t->icon); g_free(t->subtitle);
    if (t->entries) g_ptr_array_unref(t->entries);
    g_free(t);
}

static void rebuild(void) {
    g_ptr_array_set_size(flat, 0);
    GList *providers = g_list_sort(g_hash_table_get_keys(items), (GCompareFunc)g_strcmp0);
    for (GList *p = providers; p; p = p->next) {
        GPtrArray *list = g_hash_table_lookup(items, p->data);
        for (guint n = 0; n < list->len; n++) g_ptr_array_add(flat, g_ptr_array_index(list, n));
    }
    g_list_free(providers);
    if (notify) notify();
}

GPtrArray *fg_quick_settings_items(void) {
    return flat;
}

static void call_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    char *provider = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    if (reply) g_variant_unref(reply);
    else {
        fg_plugins_report(provider, "quick-settings", error->message);
        g_error_free(error);
    }
    g_free(provider);
}

void fg_quick_settings_set_active(FgQuickItem *t, gboolean active) {
    t->active = active;
    fg_plugin_call(bus, t->provider, FG_PLUGIN_QUICK_SETTINGS, "SetActive", g_variant_new("(sb)", t->id, active),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, call_done, g_strdup(t->provider));
}

void fg_quick_settings_activate_entry(FgQuickItem *t, const char *entry) {
    fg_plugin_call(bus, t->provider, FG_PLUGIN_QUICK_SETTINGS, "ActivateEntry", g_variant_new("(ss)", t->id, entry),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, call_done, g_strdup(t->provider));
}

typedef struct {
    char *provider, *id;
} MenuRequest;

static void menu_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    MenuRequest *request = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    GPtrArray *list = reply ? g_hash_table_lookup(items, request->provider) : NULL;
    for (guint n = 0; list && n < list->len; n++) {
        FgQuickItem *t = g_ptr_array_index(list, n);
        if (!g_str_equal(t->id, request->id)) continue;
        const char *subtitle;
        GVariantIter *iter;
        g_variant_get(reply, "(&sa(sssb))", &subtitle, &iter);
        g_free(t->subtitle);
        t->subtitle = *subtitle ? g_strdup(subtitle) : NULL;
        if (t->entries) g_ptr_array_unref(t->entries);
        t->entries = g_ptr_array_new_with_free_func(entry_free);
        const char *id, *label, *icon;
        gboolean checked;
        while (g_variant_iter_next(iter, "(&s&s&sb)", &id, &label, &icon, &checked)) {
            if (!*id || !*label) continue;
            FgQuickEntry *e = g_new0(FgQuickEntry, 1);
            e->id = g_strdup(id); e->label = g_strdup(label); e->icon = g_strdup(icon); e->checked = checked;
            g_ptr_array_add(t->entries, e);
        }
        g_variant_iter_free(iter);
        rebuild();
        break;
    }
    if (reply) g_variant_unref(reply);
    /* UnknownMethod just means a plain item; cancelled means a newer refresh owns the result. */
    g_clear_error(&error);
    g_free(request->provider); g_free(request->id); g_free(request);
}

static void items_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    char *provider = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_error_free(error);
        g_free(provider);
        return;
    }
    GPtrArray *list = g_ptr_array_new_with_free_func(item_free);
    if (reply) {
        fg_plugins_report(provider, "quick-settings", NULL);
        GVariantIter *iter;
        const char *id, *label, *icon;
        gboolean active;
        g_variant_get(reply, "(a(sssb))", &iter);
        while (g_variant_iter_next(iter, "(&s&s&sb)", &id, &label, &icon, &active)) {
            if (!*id || !*label) continue;
            FgQuickItem *t = g_new0(FgQuickItem, 1);
            t->provider = g_strdup(provider); t->id = g_strdup(id); t->label = g_strdup(label);
            t->icon = g_strdup(icon); t->active = active;
            g_ptr_array_add(list, t);
            MenuRequest *request = g_new0(MenuRequest, 1);
            request->provider = g_strdup(provider);
            request->id = g_strdup(id);
            fg_plugin_call(bus, provider, FG_PLUGIN_QUICK_SETTINGS, "GetMenu", g_variant_new("(s)", id),
                G_VARIANT_TYPE("(sa(sssb))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, DEADLINE_MS, refreshing,
                menu_ready, request);
        }
        g_variant_iter_free(iter);
        g_variant_unref(reply);
    } else {
        /* A plugin that has not claimed its name yet is asked again when it does. */
        g_autofree char *remote = g_dbus_error_get_remote_error(error);
        if (g_strcmp0(remote, "org.freedesktop.DBus.Error.NameHasNoOwner") &&
            g_strcmp0(remote, "org.freedesktop.DBus.Error.ServiceUnknown"))
            fg_plugins_report(provider, "quick-settings", error->message);
        g_error_free(error);
    }
    g_hash_table_replace(items, provider, list);
    rebuild();
}

static void refresh(gpointer data) {
    (void)data;
    if (!bus) return;
    if (refreshing) g_cancellable_cancel(refreshing);
    g_clear_object(&refreshing);
    refreshing = g_cancellable_new();
    char **providers = fg_plugins_providers("quick-settings");
    /* Forget providers that stopped; the others are replaced as their answers arrive. */
    GHashTableIter it; gpointer key;
    g_hash_table_iter_init(&it, items);
    gboolean dropped = FALSE;
    while (g_hash_table_iter_next(&it, &key, NULL))
        if (!g_strv_contains((const char *const *)providers, key)) {
            g_hash_table_iter_remove(&it);
            dropped = TRUE;
        }
    if (dropped) rebuild();
    for (guint n = 0; providers[n]; n++)
        fg_plugin_call(bus, providers[n], FG_PLUGIN_QUICK_SETTINGS, "GetItems", NULL, G_VARIANT_TYPE("(a(sssb))"),
            G_DBUS_CALL_FLAGS_NO_AUTO_START, DEADLINE_MS, refreshing, items_ready, g_strdup(providers[n]));
    g_strfreev(providers);
}

static void items_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    refresh(NULL);
}

/* A plugin is started before it owns its name, so ask again once a provider appears on the bus. */
static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!*new_owner || *name == ':') return;
    char **providers = fg_plugins_providers("quick-settings");
    gboolean ours = g_strv_contains((const char *const *)providers, name);
    g_strfreev(providers);
    if (ours) refresh(NULL);
}

void fg_quick_settings_init(void (*changed)(void)) {
    notify = changed;
    if (items) return;
    items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    flat = g_ptr_array_new();
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    for (int old = 0; old <= 1; old++)
        g_dbus_connection_signal_subscribe(bus, NULL, fg_plugin_api_interface(FG_PLUGIN_QUICK_SETTINGS, old),
                                           "ItemsChanged", fg_plugin_api_path(FG_PLUGIN_QUICK_SETTINGS, old), NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, items_changed, NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
                                       "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed,
                                       NULL, NULL);
    fg_plugins_watch(refresh, NULL);
    refresh(NULL);
}
