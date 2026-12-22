/* The Resource Monitor: CPU, memory, swap, graphics card, network and temperature in the top bar.
 *
 * It is a C plugin that reads its settings the way any plugin does, through stillo-plugin.h. Settings >
 * Plugins > Resource Monitor shows the form described in org.stillo.ResourceMonitor.plugin: which values to
 * show, whether each one has an icon, a label such as "CPU", or both, and how often they update. With icons,
 * each value is its own top-bar item (the tray counts them as one); with labels only, they share one item
 * without an icon.
 *
 * It also offers a desktop widget (org.stillo.DesktopWidgets1): rings for the processor, memory, swap, graphics
 * card and temperature, the processor's recent history and the network speed. The graphics card (monitor-gpu.c)
 * shows only on a computer whose card can be read; its memory shares the card's top-bar item. Settings > Widgets chooses whether the
 * monitor shows in the top bar, on the desktop or both; the shell hides whichever is not wanted. */
#include <gtk/gtk.h>
#include <libayatana-appindicator/app-indicator.h>
#include <stdio.h>
#include <string.h>
#include "sdk/stillo-plugin.h"
#include "monitor-gpu.h"

#define PLUGIN_ID "org.stillo.ResourceMonitor"

typedef struct { guint64 rx, tx; } Traffic;
typedef struct { guint64 total, idle; } Cpu;

enum { CPU, MEMORY, SWAP, GPU, GPU_MEMORY, UPLOAD, DOWNLOAD, TEMPERATURE, METRICS };
typedef struct {
    const char *key, *legacy, *name, *label, *icon, *fallback_icon;
} Metric;
/* key: the plugin setting; legacy: the GSettings key used before plugin settings existed. */
static const Metric metrics[METRICS] = {
    {"show-cpu", "monitor-cpu", "CPU", "CPU", "cpu-symbolic", "utilities-system-monitor-symbolic"},
    {"show-memory", "monitor-memory", "Memory", "RAM", "memory-symbolic", "media-flash-symbolic"},
    {"show-swap", "monitor-swap", "Swap", "Swap", "drive-harddisk-solidstate-symbolic", "drive-harddisk-symbolic"},
    {"show-gpu", NULL, "Graphics Card", "GPU", "stillo-gpu-symbolic", "video-display-symbolic"},
    {"show-gpu-memory", NULL, "Graphics Memory", "VRAM", "stillo-gpu-symbolic", "video-display-symbolic"},
    {"show-upload", "monitor-upload", "Upload", "Up", "network-transmit-symbolic", "go-up-symbolic"},
    {"show-download", "monitor-download", "Download", "Down", "network-receive-symbolic", "go-down-symbolic"},
    {"show-temperature", NULL, "Temperature", "Temp", "sensors-temperature-symbolic", "temperature-symbolic"},
};

static StilloSettings *settings;
static GSettings *prefs;
static AppIndicator *combined, *items[METRICS];
static Cpu previous_cpu;
static GHashTable *previous_links;
static gint64 previous_time;
static guint timer;
static char *temperature_path;
static double fractions[METRICS]; /* 0..1 for the rings, -1 when unknown (set in main) */
static char values[METRICS][24]; /* the latest readings, "…" until the first */
#define HISTORY 60
static double history[HISTORY]; /* the processor load, oldest first */
static guint history_len;
static GDBusConnection *widget_bus;
static void widget_changed(void);

/* ---- Reading the system ---- */

static gboolean read_cpu(Cpu *cpu) {
    FILE *f = fopen("/proc/stat", "r");
    unsigned long long user, nice, sys, idle, wait, irq, softirq, steal;
    if (!f) return FALSE;
    int count = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                       &user, &nice, &sys, &idle, &wait, &irq, &softirq, &steal);
    fclose(f);
    if (count != 8) return FALSE;
    cpu->idle = idle + wait;
    cpu->total = user + nice + sys + cpu->idle + irq + softirq + steal;
    return TRUE;
}

static void memory_values(char memory[24], char swap[24]) {
    g_autofree char *data = NULL;
    if (!g_file_get_contents("/proc/meminfo", &data, NULL, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
    guint64 total = 0, available = 0, swtotal = 0, swfree = 0;
    for (guint i = 0; lines[i]; i++) {
        char key[32]; unsigned long long value;
        if (sscanf(lines[i], "%31[^:]: %llu", key, &value) != 2) continue;
        if (g_str_equal(key, "MemTotal")) total = value;
        else if (g_str_equal(key, "MemAvailable")) available = value;
        else if (g_str_equal(key, "SwapTotal")) swtotal = value;
        else if (g_str_equal(key, "SwapFree")) swfree = value;
    }
    if (total) {
        fractions[MEMORY] = (double)(total - MIN(total, available)) / total;
        g_snprintf(memory, 24, "%.0f%%", 100.0 * fractions[MEMORY]);
    }
    if (swtotal) {
        fractions[SWAP] = (double)(swtotal - MIN(swtotal, swfree)) / swtotal;
        g_snprintf(swap, 24, "%.0f%%", 100.0 * fractions[SWAP]);
    } else {
        fractions[SWAP] = 0;
        g_strlcpy(swap, "off", 24);
    }
}

static char *rate(double value) {
    const char *units[] = {"B/s", "KiB/s", "MiB/s", "GiB/s"};
    guint i = 0;
    while (value >= 1024 && i + 1 < G_N_ELEMENTS(units)) { value /= 1024; i++; }
    return g_strdup_printf("%.*f %s", i && value < 10, value, units[i]);
}

static gboolean network_rates(Traffic *delta) {
    g_autofree char *data = NULL;
    if (!g_file_get_contents("/proc/net/dev", &data, NULL, NULL)) return FALSE;
    GHashTable *current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        char *sep = strrchr(lines[i], ':');
        if (!sep) continue;
        *sep++ = 0;
        char *name = g_strstrip(lines[i]);
        if (g_str_equal(name, "lo")) continue;
        unsigned long long rx, tx;
        if (sscanf(sep, "%llu %*s %*s %*s %*s %*s %*s %*s %llu", &rx, &tx) != 2) continue;
        Traffic *t = g_new(Traffic, 1);
        *t = (Traffic){rx, tx};
        Traffic *prev = previous_links ? g_hash_table_lookup(previous_links, name) : NULL;
        if (prev && rx >= prev->rx && tx >= prev->tx) {
            delta->rx += rx - prev->rx;
            delta->tx += tx - prev->tx;
        }
        g_hash_table_insert(current, g_strdup(name), t);
    }
    gboolean have_previous = previous_links != NULL;
    g_clear_pointer(&previous_links, g_hash_table_unref);
    previous_links = current;
    return have_previous;
}

/* The processor's temperature sensor: a hwmon driver for the CPU package, else the first thermal zone
 * of an x86 package or a CPU. NULL when the machine (or a VM) exposes none. */
static char *find_temperature(void) {
    static const char *const drivers[] = {"coretemp", "k10temp", "zenpower", "cpu_thermal", "soc_thermal", NULL};
    g_autoptr(GDir) dir = g_dir_open("/sys/class/hwmon", 0, NULL);
    const char *entry;
    while (dir && (entry = g_dir_read_name(dir))) {
        g_autofree char *name_file = g_build_filename("/sys/class/hwmon", entry, "name", NULL);
        g_autofree char *name = NULL;
        if (!g_file_get_contents(name_file, &name, NULL, NULL)) continue;
        if (!g_strv_contains(drivers, g_strstrip(name))) continue;
        char *input = g_build_filename("/sys/class/hwmon", entry, "temp1_input", NULL);
        if (g_file_test(input, G_FILE_TEST_EXISTS)) return input;
        g_free(input);
    }
    g_autoptr(GDir) zones = g_dir_open("/sys/class/thermal", 0, NULL);
    while (zones && (entry = g_dir_read_name(zones))) {
        if (!g_str_has_prefix(entry, "thermal_zone")) continue;
        g_autofree char *type_file = g_build_filename("/sys/class/thermal", entry, "type", NULL);
        g_autofree char *type = NULL;
        if (!g_file_get_contents(type_file, &type, NULL, NULL)) continue;
        g_strstrip(type);
        if (g_str_equal(type, "x86_pkg_temp") || g_str_has_prefix(type, "cpu") || g_str_has_prefix(type, "soc"))
            return g_build_filename("/sys/class/thermal", entry, "temp", NULL);
    }
    return NULL;
}

static void temperature_value(char text[24]) {
    g_autofree char *data = NULL;
    if (!temperature_path || !g_file_get_contents(temperature_path, &data, NULL, NULL)) {
        g_strlcpy(text, "n/a", 24);
        return;
    }
    double celsius = g_ascii_strtod(data, NULL) / 1000.0;
    fractions[TEMPERATURE] = CLAMP(celsius / 100.0, 0, 1);
    g_autofree char *units = stillo_settings_get_string(settings, "temperature-unit");
    if (g_strcmp0(units, "fahrenheit") == 0) g_snprintf(text, 24, "%.0f°F", celsius * 9 / 5 + 32);
    else g_snprintf(text, 24, "%.0f°C", celsius);
}

/* Whether a value can be shown on this computer at all: a graphics card that can be read, a temperature
 * sensor. Values that cannot are left out of the top bar, the menu and the widget. */
static gboolean available(guint metric) {
    if (metric == GPU) return gpu_available();
    if (metric == GPU_MEMORY) return gpu_available() && gpu_has_memory();
    if (metric == TEMPERATURE) return temperature_path != NULL;
    return TRUE;
}

static gboolean wanted(guint metric) {
    return available(metric) && stillo_settings_get_boolean(settings, metrics[metric].key);
}

/* The graphics card is read only while one of its values is shown, so the NVIDIA library stays unloaded
 * otherwise. */
static void gpu_values(void) {
    if (!stillo_settings_get_boolean(settings, "show-gpu") && !stillo_settings_get_boolean(settings, "show-gpu-memory"))
        return;
    GpuReading gpu;
    if (!gpu_read(&gpu)) {
        fractions[GPU] = fractions[GPU_MEMORY] = -1;
        g_strlcpy(values[GPU], "n/a", 24);
        g_strlcpy(values[GPU_MEMORY], "n/a", 24);
        return;
    }
    fractions[GPU] = gpu.busy;
    g_snprintf(values[GPU], 24, "%.0f%%", 100.0 * gpu.busy);
    fractions[GPU_MEMORY] = gpu.memory;
    if (gpu.memory >= 0) g_snprintf(values[GPU_MEMORY], 24, "%.0f%%", 100.0 * gpu.memory);
    else g_strlcpy(values[GPU_MEMORY], "n/a", 24);
}

/* ---- The top bar ---- */

static const char *style(void) {
    static char current[16];
    g_autofree char *value = stillo_settings_get_string(settings, "style");
    g_strlcpy(current, value && (g_str_equal(value, "labels") || g_str_equal(value, "both")) ? value : "icons",
              sizeof current);
    return current;
}

static const char *icon_for(guint metric) {
    GtkIconTheme *theme = gtk_icon_theme_get_default();
    return gtk_icon_theme_has_icon(theme, metrics[metric].icon) ? metrics[metric].icon : metrics[metric].fallback_icon;
}


static void render(void);
static void sync_menus(void);
static gboolean gpu_was_available;

/* Takes new readings. Rates and the processor load compare with the previous reading. */
static gboolean sample(gpointer unused) {
    (void)unused;
    gint64 now = g_get_monotonic_time();
    Cpu cpu = {0};
    char *load = values[CPU], *memory = values[MEMORY], *swap = values[SWAP], *heat = values[TEMPERATURE];
    if (read_cpu(&cpu)) {
        if (previous_cpu.total && cpu.total > previous_cpu.total && cpu.idle >= previous_cpu.idle) {
            guint64 ticks = cpu.total - previous_cpu.total;
            fractions[CPU] = (double)(ticks - MIN(ticks, cpu.idle - previous_cpu.idle)) / ticks;
            g_snprintf(load, 24, "%.0f%%", 100.0 * fractions[CPU]);
            if (history_len == HISTORY) memmove(history, history + 1, sizeof history[0] * (HISTORY - 1));
            else history_len++;
            history[history_len - 1] = fractions[CPU];
        }
        previous_cpu = cpu;
    }
    memory_values(memory, swap);
    gpu_values();
    temperature_value(heat);
    if (gpu_was_available != gpu_available()) { /* the card could not be read after all */
        gpu_was_available = gpu_available();
        sync_menus();
    }
    Traffic delta = {0};
    gboolean measured = network_rates(&delta) && previous_time && now > previous_time;
    double seconds = (now - previous_time) / 1e6;
    if (measured) {
        g_autofree char *up = rate(delta.tx / seconds), *down = rate(delta.rx / seconds);
        g_strlcpy(values[UPLOAD], up, 24);
        g_strlcpy(values[DOWNLOAD], down, 24);
    }
    previous_time = now;
    render();
    widget_changed();
    return G_SOURCE_CONTINUE;
}

/* Shows the latest readings the way the settings ask. */
static void render(void) {
    const char *mode = style();
    gboolean icons = !g_str_equal(mode, "labels"), words = !g_str_equal(mode, "icons");
    GString *line = g_string_new(NULL);
    guint shown = 0;
    /* With icons, the graphics memory joins the graphics card's item, since both would show the card's icon. */
    gboolean shared = icons && wanted(GPU) && wanted(GPU_MEMORY);
    for (guint i = 0; i < METRICS; i++) {
        gboolean on = wanted(i);
        shown += on;
        /* Network arrows stand in for an icon when the label is the only thing shown. */
        const char *label = i == UPLOAD && !icons ? "↑" : i == DOWNLOAD && !icons ? "↓" : metrics[i].label;
        g_autofree char *text = words || (i == GPU_MEMORY && icons) ? g_strdup_printf("%s %s", label, values[i])
                                                                    : g_strdup(values[i]);
        if (i == GPU && shared) {
            char *both = g_strdup_printf("%s · %s %s", text, metrics[GPU_MEMORY].label, values[GPU_MEMORY]);
            g_free(text);
            text = both;
        }
        if (i == GPU_MEMORY && shared) on = FALSE;
        if (on && !icons) {
            if (line->len) g_string_append(line, "   ");
            g_string_append(line, text);
        }
        if (on && icons) {
            app_indicator_set_icon_full(items[i], icon_for(i), metrics[i].name);
            app_indicator_set_label(items[i], text, "");
        }
        app_indicator_set_status(items[i], on && icons ? APP_INDICATOR_STATUS_ACTIVE : APP_INDICATOR_STATUS_PASSIVE);
    }
    /* Labels only: one item with no icon. Nothing chosen: the plain icon, so the menu stays reachable. */
    gboolean alone = shown == 0;
    app_indicator_set_icon_full(combined, alone ? "utilities-system-monitor-symbolic" : "", "Resource Monitor");
    app_indicator_set_label(combined, alone ? "" : line->str, "");
    app_indicator_set_status(combined, alone || !icons ? APP_INDICATOR_STATUS_ACTIVE : APP_INDICATOR_STATUS_PASSIVE);
    g_string_free(line, TRUE);
}

static void schedule(void) {
    double seconds = stillo_settings_get_number(settings, "interval");
    if (timer) g_source_remove(timer);
    timer = g_timeout_add_seconds((guint)CLAMP(seconds, 1, 60), sample, NULL);
}

/* ---- The menu ---- */

static gboolean updating_menus;
static GPtrArray *checks; /* every metric check item in every menu, with "metric" data */

static void metric_toggled(GtkCheckMenuItem *item, gpointer data) {
    if (updating_menus) return;
    stillo_settings_set_string(settings, metrics[GPOINTER_TO_UINT(data)].key,
                               gtk_check_menu_item_get_active(item) ? "true" : "false");
}

static void sync_menus(void) {
    updating_menus = TRUE;
    for (guint n = 0; n < checks->len; n++) {
        GtkCheckMenuItem *item = g_ptr_array_index(checks, n);
        guint metric = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(item), "metric"));
        gtk_check_menu_item_set_active(item, stillo_settings_get_boolean(settings, metrics[metric].key));
        gtk_widget_set_visible(GTK_WIDGET(item), available(metric));
    }
    updating_menus = FALSE;
}

static void open_settings(GtkMenuItem *item, gpointer unused) {
    (void)item; (void)unused;
    stillo_settings_open(settings);
}

static void open_monitor(GtkMenuItem *item, gpointer unused) {
    (void)item; (void)unused;
    GError *error = NULL;
    /* Stillo's own System Monitor (the stillo-monitor package), else whatever task manager is there. */
    g_autofree char *own = g_find_program_in_path("stillo-monitor");
    if (!g_spawn_command_line_async(own ? "stillo-monitor" : "xfce4-taskmanager", &error)) {
        GtkWidget *dialog = gtk_message_dialog_new(NULL, 0, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                                    "Could not open System Monitor: %s", error->message);
        g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
        gtk_widget_show(dialog);
        g_error_free(error);
    }
}

static void deactivate(GtkMenuItem *item, gpointer unused) {
    (void)item; (void)unused;
    g_settings_set_boolean(prefs, "resource-monitor-enabled", FALSE);
    g_settings_sync();
}

static GtkWidget *add_item(GtkWidget *menu, const char *label, GCallback callback) {
    GtkWidget *item = gtk_menu_item_new_with_label(label);
    g_signal_connect(item, "activate", callback, NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return item;
}

/* Each top-bar item gets its own copy of the same menu. */
static GtkMenu *build_menu(void) {
    GtkWidget *menu = gtk_menu_new();
    for (guint i = 0; i < METRICS; i++) {
        GtkWidget *item = gtk_check_menu_item_new_with_label(metrics[i].name);
        g_object_set_data(G_OBJECT(item), "metric", GUINT_TO_POINTER(i));
        g_signal_connect(item, "toggled", G_CALLBACK(metric_toggled), GUINT_TO_POINTER(i));
        g_ptr_array_add(checks, item);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    add_item(menu, "Resource Monitor Settings…", G_CALLBACK(open_settings));
    add_item(menu, "Open System Monitor", G_CALLBACK(open_monitor));
    add_item(menu, "Turn Off Resource Monitor", G_CALLBACK(deactivate));
    gtk_widget_show_all(menu);
    return GTK_MENU(menu);
}

static AppIndicator *indicator(const char *id, const char *icon, const char *title) {
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    AppIndicator *made = app_indicator_new(id, icon, APP_INDICATOR_CATEGORY_SYSTEM_SERVICES);
    G_GNUC_END_IGNORE_DEPRECATIONS
    app_indicator_set_title(made, title);
    app_indicator_set_menu(made, build_menu());
    return made;
}

static void settings_changed(gpointer unused) {
    (void)unused;
    sync_menus();
    temperature_value(values[TEMPERATURE]); /* the unit may have changed */
    render();
    widget_changed();
    schedule();
}

/* ---- The desktop widget ---- */

static const char widget_xml[] =
    "<node><interface name='org.stillo.DesktopWidgets1'>"
    "<method name='GetWidgets'><arg type='a(sa{sv})' direction='out'/></method>"
    "<method name='Activate'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>"
    "<signal name='WidgetsChanged'/></interface></node>";

static void open_monitor(GtkMenuItem *item, gpointer unused);

static GVariant *widget_content(void) {
    static const char *const short_names[METRICS] = {"CPU", "Memory", "Swap", "GPU", "VRAM", "Up", "Down", "Temp"};
    GVariantBuilder content, gauges, rows;
    g_variant_builder_init(&content, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_init(&gauges, G_VARIANT_TYPE("a(ssd)"));
    g_variant_builder_init(&rows, G_VARIANT_TYPE("a(sss)"));
    for (guint i = 0; i < METRICS; i++) {
        if (i == UPLOAD || i == DOWNLOAD || !wanted(i)) continue;
        g_variant_builder_add(&gauges, "(ssd)", short_names[i], values[i], fractions[i]);
    }
    gboolean up = stillo_settings_get_boolean(settings, "show-upload");
    gboolean down = stillo_settings_get_boolean(settings, "show-download");
    if (up || down) {
        g_autofree char *speeds = g_strdup_printf("%s%s%s%s%s", up ? "\u2191 " : "", up ? values[UPLOAD] : "",
                                                  up && down ? "   " : "", down ? "\u2193 " : "", down ? values[DOWNLOAD] : "");
        g_variant_builder_add(&rows, "(sss)", "network-transmit-receive-symbolic", "Network", speeds);
    }
    g_variant_builder_add(&content, "{sv}", "title", g_variant_new_string("Resources"));
    g_variant_builder_add(&content, "{sv}", "icon", g_variant_new_string("utilities-system-monitor-symbolic"));
    g_variant_builder_add(&content, "{sv}", "size", g_variant_new_string("medium"));
    const char *sizes[] = {"small", "medium", "large", NULL};
    g_variant_builder_add(&content, "{sv}", "sizes", g_variant_new_strv(sizes, -1));
    g_variant_builder_add(&content, "{sv}", "gauges", g_variant_builder_end(&gauges));
    g_variant_builder_add(&content, "{sv}", "rows", g_variant_builder_end(&rows));
    if (stillo_settings_get_boolean(settings, "show-cpu") && history_len > 1) {
        g_variant_builder_add(&content, "{sv}", "chart",
                              g_variant_new_fixed_array(G_VARIANT_TYPE_DOUBLE, history, history_len, sizeof history[0]));
        g_variant_builder_add(&content, "{sv}", "chart-label", g_variant_new_string("Processor"));
    }
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(sa{sv})"));
    g_variant_builder_add(&list, "(s@a{sv})", "resources", g_variant_builder_end(&content));
    return g_variant_new("(@a(sa{sv}))", g_variant_builder_end(&list));
}

static void widget_call(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                        const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    if (g_str_equal(method, "GetWidgets")) {
        g_dbus_method_invocation_return_value(invocation, widget_content());
        return;
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
    open_monitor(NULL, NULL); /* a click on the widget */
}

static void widget_changed(void) {
    if (widget_bus)
        g_dbus_connection_emit_signal(widget_bus, NULL, "/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1",
                                      "WidgetsChanged", NULL, NULL);
}

static void bus_acquired(GDBusConnection *connection, const char *name, gpointer data) {
    (void)name; (void)data;
    static const GDBusInterfaceVTable vtable = {.method_call = widget_call};
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(widget_xml, NULL);
    g_autoptr(GError) error = NULL;
    if (!g_dbus_connection_register_object(connection, "/org/stillo/DesktopWidgets", info->interfaces[0], &vtable,
                                           NULL, NULL, &error)) {
        g_warning("Resource Monitor widget: %s", error->message);
        return;
    }
    widget_bus = connection;
}

/* Before plugin settings existed, the values to show were GSettings keys. Carry over the ones a person
 * turned off, once, so an upgrade keeps their top bar as it was. */
static void migrate(void) {
    if (stillo_settings_is_set(settings, "style")) return;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    gboolean changed = FALSE;
    for (guint i = 0; schema && i < METRICS; i++) {
        if (!metrics[i].legacy || !g_settings_schema_has_key(schema, metrics[i].legacy)) continue;
        if (stillo_settings_is_set(settings, metrics[i].key)) continue;
        g_autoptr(GVariant) user = g_settings_get_user_value(prefs, metrics[i].legacy);
        if (!user) continue;
        stillo_settings_set_string(settings, metrics[i].key, g_variant_get_boolean(user) ? "true" : "false");
        changed = TRUE;
    }
    /* Upgraded desktops showed words ("CPU 12%"); new ones start with icons. */
    if (changed) stillo_settings_set_string(settings, "style", "labels");
}

/* The library warns once per item that it is deprecated; with one item per value that fills the log. */
static void quiet_deprecation(const char *domain, GLogLevelFlags level, const char *message, gpointer data) {
    (void)data;
    if (!strstr(message, "is deprecated")) g_log_default_handler(domain, level, message, NULL);
}

int main(int argc, char **argv) {
    gtk_init(&argc, &argv);
    g_log_set_handler("libayatana-appindicator", G_LOG_LEVEL_WARNING, quiet_deprecation, NULL);
    prefs = g_settings_new("org.stillo.desktop");
    settings = stillo_settings_new(PLUGIN_ID);
    /* The installed manifest gives the defaults; these cover a monitor run straight from a build tree. */
    static const char *const fallbacks[][2] = {
        {"show-cpu", "true"}, {"show-memory", "true"}, {"show-swap", "false"}, {"show-upload", "true"},
        {"show-download", "true"}, {"show-temperature", "false"}, {"show-gpu", "true"}, {"show-gpu-memory", "false"},
        {"style", "icons"}, {"interval", "2"},
        {"temperature-unit", "celsius"}};
    for (guint n = 0; n < G_N_ELEMENTS(fallbacks); n++) {
        g_autofree char *known = stillo_settings_get_string(settings, fallbacks[n][0]);
        if (!known) stillo_settings_set_default(settings, fallbacks[n][0], fallbacks[n][1]);
    }
    migrate();
    temperature_path = find_temperature();
    gpu_find();
    gpu_was_available = gpu_available();
    for (guint i = 0; i < METRICS; i++) {
        fractions[i] = -1;
        g_strlcpy(values[i], "…", sizeof values[i]);
    }
    checks = g_ptr_array_new();
    /* The tray sorts items by their ID, so the combined item comes first and the values follow in order. */
    combined = indicator("stillo-resource-monitor", "utilities-system-monitor-symbolic", "Resource Monitor");
    for (guint i = 0; i < METRICS; i++) {
        g_autofree char *id = g_strdup_printf("stillo-resource-monitor-%u-%s", i + 1, metrics[i].key + strlen("show-"));
        items[i] = indicator(id, icon_for(i), metrics[i].name);
    }
    sync_menus();
    stillo_settings_on_change(settings, settings_changed, NULL);
    g_bus_own_name(G_BUS_TYPE_SESSION, PLUGIN_ID, G_BUS_NAME_OWNER_FLAGS_NONE, bus_acquired, NULL, NULL, NULL, NULL);
    sample(NULL);
    schedule();
    gtk_main();
    return 0;
}
