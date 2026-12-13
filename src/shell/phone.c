/* The Valent client behind the Phone pill and Settings > Phone (see phone.h). Every refresh reads the whole
 * picture again (devices, then each device's actions) and swaps it in at once, so readers never see half
 * an update. Calls never auto-start Valent: it runs only when the session or the user starts it. */
#include "phone.h"

#include <string.h>

#define DEVICE_IFACE "ca.andyholmes.Valent.Device"

typedef struct {
    FgPhoneChanged changed;
    gpointer data;
} Watcher;

static GDBusConnection *bus;
static GArray *watchers;
static GPtrArray *devices, *building;
static gboolean running, known, fetching, again;
static guint pending, refresh_source;

static void phone_free(gpointer data) {
    FgPhone *p = data;
    g_free(p->id); g_free(p->path); g_free(p->name); g_free(p->icon);
    g_clear_pointer(&p->actions, g_hash_table_unref);
    g_free(p);
}

static int rank(const FgPhone *p) {
    if ((p->state & FG_PHONE_PAIRED) && (p->state & FG_PHONE_CONNECTED)) return 0;
    if (p->state & FG_PHONE_PAIRED) return 1;
    if (p->state & FG_PHONE_PAIR_INCOMING) return 2;
    return 3;
}

static int by_rank(gconstpointer a, gconstpointer b) {
    const FgPhone *x = *(FgPhone *const *)a, *y = *(FgPhone *const *)b;
    int d = rank(x) - rank(y);
    return d ? d : g_utf8_collate(x->name ? x->name : "", y->name ? y->name : "");
}

static void notify_all(void) {
    for (guint i = 0; watchers && i < watchers->len; i++) {
        Watcher *w = &g_array_index(watchers, Watcher, i);
        w->changed(w->data);
    }
}

static void fetch(void);

static void finish(void) {
    g_ptr_array_sort(building, by_rank);
    g_ptr_array_unref(devices);
    devices = building;
    building = NULL;
    known = TRUE;
    fetching = FALSE;
    notify_all();
    if (again) {
        again = FALSE;
        fetch();
    }
}

static void actions_ready(GObject *source, GAsyncResult *result, gpointer data) {
    FgPhone *p = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) {
        GVariant *all = g_variant_get_child_value(reply, 0);
        GVariantIter it;
        const char *name;
        gboolean enabled;
        GVariant *state;
        g_variant_iter_init(&it, all);
        while (g_variant_iter_next(&it, "{&s(b&g@av)}", &name, &enabled, NULL, &state)) {
            if (enabled) g_hash_table_add(p->actions, g_strdup(name));
            if (g_str_equal(name, "battery.state") && g_variant_n_children(state) == 1) {
                GVariant *boxed = g_variant_get_child_value(state, 0);
                GVariant *dict = g_variant_get_variant(boxed);
                double level = -1;
                gboolean present = FALSE;
                if (g_variant_is_of_type(dict, G_VARIANT_TYPE_VARDICT)) {
                    g_variant_lookup(dict, "is-present", "b", &present);
                    g_variant_lookup(dict, "percentage", "d", &level);
                    g_variant_lookup(dict, "charging", "b", &p->charging);
                }
                if (present && level >= 0) p->battery = (int)(level + 0.5);
                g_variant_unref(dict);
                g_variant_unref(boxed);
            }
            g_variant_unref(state);
        }
        g_variant_unref(all);
        g_variant_unref(reply);
    }
    if (--pending == 0) finish();
}

static void objects_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    building = g_ptr_array_new_with_free_func(phone_free);
    running = reply != NULL;
    if (reply) {
        GVariant *objects = g_variant_get_child_value(reply, 0);
        GVariantIter it;
        const char *path;
        GVariant *ifaces;
        g_variant_iter_init(&it, objects);
        while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            GVariant *props = g_variant_lookup_value(ifaces, DEVICE_IFACE, G_VARIANT_TYPE_VARDICT);
            if (props) {
                FgPhone *p = g_new0(FgPhone, 1);
                p->path = g_strdup(path);
                p->battery = -1;
                p->actions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
                g_variant_lookup(props, "Id", "s", &p->id);
                g_variant_lookup(props, "Name", "s", &p->name);
                g_variant_lookup(props, "IconName", "s", &p->icon);
                g_variant_lookup(props, "State", "u", &p->state);
                if (p->id) g_ptr_array_add(building, p);
                else phone_free(p);
                g_variant_unref(props);
            }
            g_variant_unref(ifaces);
        }
        g_variant_unref(objects);
        g_variant_unref(reply);
    }
    if (!building->len) {
        finish();
        return;
    }
    pending = building->len;
    for (guint i = 0; i < building->len; i++) {
        FgPhone *p = g_ptr_array_index(building, i);
        g_dbus_connection_call(bus, FG_PHONE_SERVICE, p->path, "org.gtk.Actions", "DescribeAll", NULL,
                               G_VARIANT_TYPE("(a{s(bgav)})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL,
                               actions_ready, p);
    }
}

static void fetch(void) {
    if (!bus) return;
    if (fetching) {
        again = TRUE;
        return;
    }
    fetching = TRUE;
    g_dbus_connection_call(bus, FG_PHONE_SERVICE, FG_PHONE_PATH, "org.freedesktop.DBus.ObjectManager",
                           "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, objects_ready, NULL);
}

static gboolean fetch_due(gpointer data) {
    (void)data;
    refresh_source = 0;
    fetch();
    return G_SOURCE_REMOVE;
}

static void valent_signal(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    if (refresh_source) g_source_remove(refresh_source);
    refresh_source = g_timeout_add(120, fetch_due, NULL);
}

void fg_phone_watch(FgPhoneChanged changed, gpointer data) {
    if (!watchers) {
        watchers = g_array_new(FALSE, FALSE, sizeof(Watcher));
        devices = g_ptr_array_new_with_free_func(phone_free);
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (bus) {
            g_dbus_connection_signal_subscribe(bus, FG_PHONE_SERVICE, NULL, NULL, NULL, NULL,
                                               G_DBUS_SIGNAL_FLAGS_NONE, valent_signal, NULL, NULL);
            g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
                                               "NameOwnerChanged", "/org/freedesktop/DBus", FG_PHONE_SERVICE,
                                               G_DBUS_SIGNAL_FLAGS_NONE, valent_signal, NULL, NULL);
        }
        fetch();
    }
    Watcher w = {changed, data};
    if (changed) g_array_append_val(watchers, w);
}

GPtrArray *fg_phone_devices(void) {
    if (!devices) devices = g_ptr_array_new_with_free_func(phone_free);
    return devices;
}

const FgPhone *fg_phone_find(const char *id) {
    GPtrArray *all = fg_phone_devices();
    for (guint i = 0; id && i < all->len; i++) {
        FgPhone *p = g_ptr_array_index(all, i);
        if (g_strcmp0(p->id, id) == 0) return p;
    }
    return NULL;
}

const FgPhone *fg_phone_primary(void) {
    GPtrArray *all = fg_phone_devices();
    /* Sorted: a connected paired phone comes first, then paired ones. */
    if (all->len && (((FgPhone *)g_ptr_array_index(all, 0))->state & FG_PHONE_PAIRED))
        return g_ptr_array_index(all, 0);
    return NULL;
}

gboolean fg_phone_running(void) {
    return running;
}

gboolean fg_phone_known(void) {
    return known;
}

gboolean fg_phone_installed(void) {
    g_autofree char *program = g_find_program_in_path("valent");
    return program != NULL;
}

gboolean fg_phone_start(void) {
    if (!fg_phone_installed()) return FALSE;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_INHERIT);
    const char *display = g_getenv("DISPLAY");
    if (g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0 && display && *display)
        g_subprocess_launcher_setenv(launcher, "GDK_BACKEND", "x11", TRUE);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child =
        g_subprocess_launcher_spawn(launcher, &error, "valent", "--gapplication-service", NULL);
    if (!child) {
        g_warning("Could not start Valent: %s", error->message);
        return FALSE;
    }
    return TRUE;
}

void fg_phone_quit(void) {
    if (!bus || !running) return;
    g_dbus_connection_call(bus, FG_PHONE_SERVICE, FG_PHONE_PATH, "org.gtk.Actions", "Activate",
                           g_variant_new("(s@av@a{sv})", "quit", g_variant_new_array(G_VARIANT_TYPE_VARIANT, NULL, 0),
                                         g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
                           NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, NULL, NULL);
}

gboolean fg_phone_can(const FgPhone *phone, const char *action) {
    return phone && phone->actions && g_hash_table_contains(phone->actions, action);
}

void fg_phone_activate(const FgPhone *phone, const char *action, GVariant *parameter) {
    if (!bus || !phone) {
        if (parameter) g_variant_unref(g_variant_ref_sink(parameter));
        return;
    }
    GVariantBuilder args;
    g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
    if (parameter) g_variant_builder_add(&args, "v", parameter);
    g_dbus_connection_call(bus, FG_PHONE_SERVICE, phone->path, "org.gtk.Actions", "Activate",
                           g_variant_new("(sav@a{sv})", action, &args,
                                         g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
                           NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, NULL, NULL);
}

void fg_phone_send_uris(const FgPhone *phone, const char *const *uris) {
    if (uris && uris[0]) fg_phone_activate(phone, "share.uris", g_variant_new_strv(uris, -1));
}

char *fg_phone_battery_text(const FgPhone *phone) {
    if (!phone || phone->battery < 0) return NULL;
    return phone->charging ? g_strdup_printf("%d%% · Charging", phone->battery)
                           : g_strdup_printf("%d%%", phone->battery);
}

char *fg_phone_status_text(const FgPhone *phone) {
    if (phone->state & FG_PHONE_PAIR_INCOMING) return g_strdup("Wants to pair");
    if (phone->state & FG_PHONE_PAIR_OUTGOING) return g_strdup("Waiting for the phone to accept…");
    if (!(phone->state & FG_PHONE_PAIRED))
        return g_strdup(phone->state & FG_PHONE_CONNECTED ? "Not paired" : "Not paired · Not connected");
    if (!(phone->state & FG_PHONE_CONNECTED)) return g_strdup("Not connected");
    if (phone->battery >= 0)
        return g_strdup_printf("Connected · %d%% battery%s", phone->battery, phone->charging ? ", charging" : "");
    return g_strdup("Connected");
}

const char *fg_phone_icon(const FgPhone *phone) {
    const char *icon = phone ? phone->icon : NULL;
    if (icon && (strstr(icon, "laptop") || strstr(icon, "computer") || strstr(icon, "desktop")))
        return "computer-symbolic";
    return "phone-symbolic";
}

GSettings *fg_phone_plugin_settings(const FgPhone *phone, const char *module, gboolean common) {
    if (!phone || !phone->id) return NULL;
    g_autofree char *id = common ? g_strdup("ca.andyholmes.Valent.Plugin")
                                 : g_strdup_printf("ca.andyholmes.Valent.Plugin.%s", module);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    if (!schema) return NULL;
    g_autofree char *path = g_strdup_printf("/ca/andyholmes/valent/device/%s/plugin/%s/", phone->id, module);
    return g_settings_new_full(schema, NULL, path);
}
