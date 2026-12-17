/* Settings > Power: the battery at a glance, its top-bar and warning options, its health, and the power mode.
 *
 *   [ ▭▭▭▭▯ ]  73%                    hero: drawn battery, charge, state and time
 *              Charging · 40 min until full
 *   Battery            Show percentage in the top bar / Low battery warning / Warn at
 *   Battery health     Maximum capacity, condition, charge cycles, battery model
 *   Power              Power source, power mode, what happens when the battery is critically low
 *
 * UPower is D-Bus activated, so its calls may start it. A desktop without a battery gets the Power group only.
 * The page follows UPower and the profile daemon while it is shown. */
#define _GNU_SOURCE
#include "settings.h"
#include <math.h>
#include <stdlib.h>

#define UPOWER "org.freedesktop.UPower"
#define UPOWER_PATH "/org/freedesktop/UPower"
#define DEVICE_IFACE "org.freedesktop.UPower.Device"
#define DISPLAY_DEVICE "/org/freedesktop/UPower/devices/DisplayDevice"

typedef struct {
    gboolean has_battery, on_battery, have_source;
    double percent, capacity;  /* capacity: full / design in percent, or 0 */
    guint32 state, technology, cycles;
    gint64 to_empty, to_full;
    char *vendor, *model, *critical_action;
    char *profile_service, *profile_path, *profile;
    GPtrArray *profiles;
} Power;

static GDBusConnection *bus;
static guint reload_source;
static gboolean reload(gpointer data);

static void power_free(gpointer data) {
    Power *p = data;
    g_free(p->vendor);
    g_free(p->model);
    g_free(p->critical_action);
    g_free(p->profile_service);
    g_free(p->profile_path);
    g_free(p->profile);
    g_ptr_array_unref(p->profiles);
    g_free(p);
}

static GVariant *get_all(const char *service, const char *path, const char *iface) {
    g_autoptr(GVariant) r = g_dbus_connection_call_sync(bus, service, path, "org.freedesktop.DBus.Properties",
        "GetAll", g_variant_new("(s)", iface), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 4000, NULL, NULL);
    return r ? g_variant_get_child_value(r, 0) : NULL;
}

/* The first laptop battery UPower knows, for its health: the display device is a sum and has none. */
static void battery_health(Power *p) {
    g_autoptr(GVariant) r = g_dbus_connection_call_sync(bus, UPOWER, UPOWER_PATH, UPOWER, "EnumerateDevices", NULL,
        G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 4000, NULL, NULL);
    if (!r) return;
    g_autoptr(GVariantIter) it = NULL;
    const char *path;
    g_variant_get(r, "(ao)", &it);
    while (g_variant_iter_next(it, "&o", &path)) {
        g_autoptr(GVariant) d = get_all(UPOWER, path, DEVICE_IFACE);
        guint32 type = 0;
        gboolean supply = FALSE;
        if (!d || !g_variant_lookup(d, "Type", "u", &type) || type != 2) continue;
        if (g_variant_lookup(d, "PowerSupply", "b", &supply) && !supply) continue;
        double full = 0, design = 0;
        g_variant_lookup(d, "EnergyFull", "d", &full);
        g_variant_lookup(d, "EnergyFullDesign", "d", &design);
        if (full > 0 && design > 0) p->capacity = MIN(100.0, 100.0 * full / design);
        else g_variant_lookup(d, "Capacity", "d", &p->capacity);
        gint32 cycles = -1;
        if (g_variant_lookup(d, "ChargeCycles", "i", &cycles) && cycles > 0) p->cycles = (guint32)cycles;
        g_variant_lookup(d, "Technology", "u", &p->technology);
        g_variant_lookup(d, "Vendor", "s", &p->vendor);
        g_variant_lookup(d, "Model", "s", &p->model);
        return;
    }
}

static void collect(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)data; (void)cancel;
    Power *p = g_new0(Power, 1);
    p->profiles = g_ptr_array_new_with_free_func(g_free);
    if (bus) {
        g_autoptr(GVariant) up = get_all(UPOWER, UPOWER_PATH, UPOWER);
        if (up) p->have_source = g_variant_lookup(up, "OnBattery", "b", &p->on_battery);
        g_autoptr(GVariant) d = get_all(UPOWER, DISPLAY_DEVICE, DEVICE_IFACE);
        if (d) {
            gboolean present = FALSE;
            guint32 type = 0;
            g_variant_lookup(d, "IsPresent", "b", &present);
            g_variant_lookup(d, "Type", "u", &type);
            p->has_battery = present && type == 2;
            g_variant_lookup(d, "Percentage", "d", &p->percent);
            g_variant_lookup(d, "State", "u", &p->state);
            g_variant_lookup(d, "TimeToEmpty", "x", &p->to_empty);
            g_variant_lookup(d, "TimeToFull", "x", &p->to_full);
        }
        if (p->has_battery) {
            battery_health(p);
            g_autoptr(GVariant) a = g_dbus_connection_call_sync(bus, UPOWER, UPOWER_PATH, UPOWER, "GetCriticalAction",
                NULL, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 4000, NULL, NULL);
            if (a) g_variant_get(a, "(s)", &p->critical_action);
        }
        const char *services[][2] = {{"org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"},
                                     {"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"}};
        for (guint i = 0; i < G_N_ELEMENTS(services) && !p->profile_service; i++) {
            g_autoptr(GVariant) pr = get_all(services[i][0], services[i][1], services[i][0]);
            if (!pr) continue;
            p->profile_service = g_strdup(services[i][0]);
            p->profile_path = g_strdup(services[i][1]);
            g_variant_lookup(pr, "ActiveProfile", "s", &p->profile);
            g_autoptr(GVariant) all = g_variant_lookup_value(pr, "Profiles", G_VARIANT_TYPE("aa{sv}"));
            if (!all) continue;
            GVariantIter iter;
            GVariant *dict;
            g_variant_iter_init(&iter, all);
            while ((dict = g_variant_iter_next_value(&iter))) {
                char *id = NULL;
                if (g_variant_lookup(dict, "Profile", "s", &id)) g_ptr_array_add(p->profiles, id);
                g_variant_unref(dict);
            }
        }
    }
    g_task_return_pointer(task, p, power_free);
}

/* ---- pieces ---- */

static gboolean charging(const Power *p) { return p->state == 1 || p->state == 5; }
static gboolean discharging(const Power *p) { return p->state == 2 || p->state == 3 || p->state == 6; }

static char *duration(gint64 seconds) {
    int minutes = (int)((seconds + 30) / 60);
    if (minutes < 60) return g_strdup_printf("%d min", MAX(minutes, 1));
    if (minutes % 60 == 0) return g_strdup_printf("%d h", minutes / 60);
    return g_strdup_printf("%d h %02d min", minutes / 60, minutes % 60);
}

static char *state_line(const Power *p) {
    if (charging(p) && p->state == 1) {
        if (p->to_full > 0) {
            g_autofree char *d = duration(p->to_full);
            return g_strdup_printf("Charging · %s until full", d);
        }
        return g_strdup("Charging");
    }
    if (p->state == 5) return g_strdup("Plugged in, not charging");
    if (p->state == 4) return g_strdup("Fully charged");
    if (discharging(p)) {
        if (p->to_empty > 0) {
            g_autofree char *d = duration(p->to_empty);
            return g_strdup_printf("On battery · %s left", d);
        }
        return g_strdup("On battery · estimating time left");
    }
    return g_strdup("Plugged in");
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

/* The battery as the top bar draws it, larger. */
static gboolean draw_hero(GtkWidget *widget, cairo_t *cr, gpointer data) {
    const Power *p = data;
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA fg, accent = {0.04, 0.52, 1, 1};
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &fg);
    gtk_style_context_lookup_color(style, "theme_selected_bg_color", &accent);
    double w = 64, h = 30, x = 2, y = (gtk_widget_get_allocated_height(widget) - h) / 2;
    cairo_set_line_width(cr, 2);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.35);
    rounded(cr, x + 1, y + 1, w - 2, h - 2, 8);
    cairo_stroke(cr);
    rounded(cr, x + w + 2, y + h / 2 - 5.5, 4, 11, 2);
    cairo_fill(cr);
    double level = CLAMP(p->percent, 0, 100) / 100.0;
    double inner = (w - 10) * level;
    if (inner > 0.5) {
        rounded(cr, x + 5, y + 5, MAX(inner, 4), h - 10, 4);
        if (charging(p) || p->state == 4) cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        else if (discharging(p) && p->percent <= 10.5) cairo_set_source_rgba(cr, 0.91, 0.36, 0.33, 1);
        else cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.85);
        cairo_fill(cr);
    }
    if (p->state == 1) {
        double cx = x + w / 2, cy = y + h / 2;
        cairo_move_to(cr, cx + 3.5, cy - 11);
        cairo_line_to(cr, cx - 7, cy + 1.5);
        cairo_line_to(cr, cx - 0.5, cy + 1.5);
        cairo_line_to(cr, cx - 3.5, cy + 11);
        cairo_line_to(cr, cx + 7, cy - 1.5);
        cairo_line_to(cr, cx + 0.5, cy - 1.5);
        cairo_close_path(cr);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 2.4);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
        cairo_stroke_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
        cairo_fill(cr);
    }
    return FALSE;
}

static void hero(GtkWidget *body, Power *p) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "fg-card");
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "fg-power-hero");
    GtkWidget *art = gtk_drawing_area_new();
    gtk_widget_set_size_request(art, 74, 44);
    gtk_widget_set_valign(art, GTK_ALIGN_CENTER);
    g_signal_connect(art, "draw", G_CALLBACK(draw_hero), p);
    gtk_box_pack_start(GTK_BOX(card), art, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    g_autofree char *level = g_strdup_printf("%.0f%%", p->percent);
    GtkWidget *big = gtk_label_new(level);
    gtk_label_set_xalign(GTK_LABEL(big), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(big), "fg-power-percent");
    g_autofree char *line = state_line(p);
    GtkWidget *small = gtk_label_new(line);
    gtk_label_set_xalign(GTK_LABEL(small), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(small), "fg-power-state");
    gtk_box_pack_start(GTK_BOX(text), big, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(text), small, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), text, TRUE, TRUE, 0);
    g_autofree char *name = g_strdup_printf("Battery %s, %s", level, line);
    atk_object_set_name(gtk_widget_get_accessible(card), name);
    gtk_box_pack_start(GTK_BOX(body), card, FALSE, FALSE, 0);
}

static void level_changed(GtkComboBox *box, gpointer data) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_int(data, "battery-low-level", atoi(id));
}

static void battery_options(GtkWidget *body, GSettings *desktop) {
    GtkWidget *group = fg_group(body, "Battery");
    GtkWidget *percent = gtk_switch_new();
    g_settings_bind(desktop, "battery-show-percentage", percent, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(group, "Show percentage in the top bar", "Beside the battery, next to the quick settings icons.", percent);
    GtkWidget *warn = gtk_switch_new();
    g_settings_bind(desktop, "battery-low-warning", warn, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(group, "Low battery warning", "A notification when the charge runs low, and again at 10% and 5%.", warn);
    GtkWidget *level = gtk_combo_box_text_new();
    const int levels[] = {10, 15, 20, 25, 30};
    for (gsize i = 0; i < G_N_ELEMENTS(levels); i++) {
        char id[8], name[8];
        g_snprintf(id, sizeof id, "%d", levels[i]);
        g_snprintf(name, sizeof name, "%d%%", levels[i]);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(level), id, name);
    }
    g_autofree char *now = g_strdup_printf("%d", g_settings_get_int(desktop, "battery-low-level"));
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(level), now)) {
        g_autofree char *name = g_strdup_printf("%s%%", now);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(level), now, name);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(level), now);
    }
    g_signal_connect(level, "changed", G_CALLBACK(level_changed), desktop);
    g_object_bind_property(warn, "active", level, "sensitive", G_BINDING_SYNC_CREATE);
    fg_row(group, "Warn at", NULL, level);
}

static void health(GtkWidget *body, Power *p) {
    if (p->capacity <= 0 && !p->cycles && !p->model && !p->vendor) return;
    GtkWidget *group = fg_group(body, "Battery health");
    if (p->capacity > 0) {
        g_autofree char *cap = g_strdup_printf("%.0f%%", p->capacity);
        fg_row(group, "Maximum capacity", "How much charge the battery holds compared with when it was new.",
               gtk_label_new(cap));
        fg_row(group, "Condition", NULL,
               gtk_label_new(p->capacity >= 80 ? "Normal" : "Service recommended"));
    }
    if (p->cycles) {
        g_autofree char *cycles = g_strdup_printf("%u", p->cycles);
        fg_row(group, "Charge cycles", NULL, gtk_label_new(cycles));
    }
    static const char *tech[] = {NULL, "Lithium-ion", "Lithium polymer", "Lithium iron phosphate", "Lead acid",
                                 "Nickel cadmium", "Nickel metal hydride"};
    const char *kind = p->technology < G_N_ELEMENTS(tech) ? tech[p->technology] : NULL;
    g_autofree char *model = g_strstrip(g_strdup_printf("%s %s", p->vendor ? p->vendor : "", p->model ? p->model : ""));
    if (*model || kind) {
        g_autofree char *line = *model && kind ? g_strdup_printf("%s · %s", model, kind) : g_strdup(*model ? model : kind);
        fg_row(group, "Battery", NULL, gtk_label_new(line));
    }
}

static void profile_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (error) {
        g_dbus_error_strip_remote_error(error);
        fg_error(error->message);
    }
    if (!reload_source) reload_source = g_timeout_add(300, reload, NULL);
}

static void profile_changed(GtkComboBox *box, gpointer data) {
    Power *p = data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || !p->profile_service || g_strcmp0(id, p->profile) == 0) return;
    g_dbus_connection_call(bus, p->profile_service, p->profile_path, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", p->profile_service, "ActiveProfile", g_variant_new_string(id)), NULL,
        G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 25000, NULL, profile_done, NULL);
}

static void power_group(GtkWidget *body, Power *p) {
    GtkWidget *group = fg_group(body, "Power");
    if (p->has_battery && p->have_source)
        fg_row(group, "Power source", NULL, gtk_label_new(p->on_battery ? "Battery" : "Power adapter"));
    if (p->profiles->len) {
        GtkWidget *modes = gtk_combo_box_text_new();
        static const char *order[] = {"power-saver", "balanced", "performance"};
        static const char *names[] = {"Power Saver", "Balanced", "Performance"};
        for (gsize i = 0; i < G_N_ELEMENTS(order); i++)
            for (guint j = 0; j < p->profiles->len; j++)
                if (g_str_equal(g_ptr_array_index(p->profiles, j), order[i]))
                    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(modes), order[i], names[i]);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(modes), p->profile);
        g_signal_connect(modes, "changed", G_CALLBACK(profile_changed), p);
        fg_row(group, "Power mode", "Power Saver lowers performance to make the battery last longer.", modes);
    } else {
        fg_row(group, "Power mode", "Install and turn on power-profiles-daemon to choose a power mode.", NULL);
    }
    if (p->critical_action) {
        const char *what = g_str_equal(p->critical_action, "Hibernate")     ? "Hibernates"
                         : g_str_equal(p->critical_action, "HybridSleep")   ? "Sleeps and saves to disk"
                         : g_str_equal(p->critical_action, "Suspend")       ? "Sleeps"
                         : g_str_equal(p->critical_action, "PowerOff")      ? "Shuts down"
                         : p->critical_action;
        fg_row(group, "When the battery is nearly empty", "The computer saves what it can first. Set by the "
               "system in /etc/UPower/UPower.conf.", gtk_label_new(what));
    }
}

/* ---- the page ---- */

static void loaded(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    GWeakRef *ref = data;
    GtkWidget *slot = g_weak_ref_get(ref);
    g_weak_ref_clear(ref);
    g_free(ref);
    Power *p = g_task_propagate_pointer(G_TASK(result), NULL);
    if (!slot) {
        if (p) power_free(p);
        return;
    }
    g_object_set_data_full(G_OBJECT(slot), "power", p, power_free);
    GList *children = gtk_container_get_children(GTK_CONTAINER(slot));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(children);
    GSettings *desktop = g_object_get_data(G_OBJECT(slot), "desktop");
    if (p->has_battery) {
        hero(slot, p);
        if (desktop) battery_options(slot, desktop);
        health(slot, p);
    } else {
        GtkWidget *note = gtk_label_new("This computer has no battery, so it always runs on external power.");
        gtk_label_set_xalign(GTK_LABEL(note), 0);
        gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(note), "fg-group-hint");
        gtk_box_pack_start(GTK_BOX(slot), note, FALSE, FALSE, 0);
    }
    power_group(slot, p);
    gtk_widget_show_all(slot);
    g_object_unref(slot);
}

static GtkWidget *shown;   /* the page's slot while it is on screen */

static void load(GtkWidget *slot) {
    GWeakRef *ref = g_new(GWeakRef, 1);
    g_weak_ref_init(ref, slot);
    GTask *task = g_task_new(NULL, NULL, loaded, ref);
    g_task_run_in_thread(task, collect);
    g_object_unref(task);
}

/* UPower updates the charge every minute or so: refill the page in place, without the spinner. */
static gboolean reload(gpointer data) {
    (void)data;
    reload_source = 0;
    if (shown && fg_settings_page == POWER) load(shown);
    return G_SOURCE_REMOVE;
}

static void changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                    const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    if (!reload_source) reload_source = g_timeout_add(300, reload, NULL);
}

static gboolean has_battery_keys(GSettings *desktop) {
    if (!desktop) return FALSE;
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    return schema && g_settings_schema_has_key(schema, "battery-low-level");
}

void fg_power_page(GtkWidget *body, GSettings *desktop) {
    if (!bus) {
        bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
        if (bus) {
            const char *names[] = {UPOWER, "org.freedesktop.UPower.PowerProfiles", "net.hadess.PowerProfiles"};
            for (gsize i = 0; i < G_N_ELEMENTS(names); i++)
                g_dbus_connection_signal_subscribe(bus, names[i], "org.freedesktop.DBus.Properties",
                    "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, changed, NULL, NULL);
        }
    }
    GtkWidget *slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 19);
    gtk_box_pack_start(GTK_BOX(body), slot, FALSE, FALSE, 0);
    if (has_battery_keys(desktop)) g_object_set_data(G_OBJECT(slot), "desktop", desktop);
    GtkWidget *spin = gtk_spinner_new();
    gtk_spinner_start(GTK_SPINNER(spin));
    gtk_box_pack_start(GTK_BOX(slot), spin, FALSE, FALSE, 0);
    if (shown) g_object_remove_weak_pointer(G_OBJECT(shown), (gpointer *)&shown);
    shown = slot;
    g_object_add_weak_pointer(G_OBJECT(slot), (gpointer *)&shown);
    load(slot);
}
