/* The connector name of a GDK monitor, such as "Virtual-1", as Stillo Displays writes it to
 * org.stillo.desktop preferred-display. GTK 3 reports it as the model on X11. On Wayland the model is the
 * EDID name, so the connector comes from xdg-output (version 2 adds the name event). */
#include "shell.h"
#include <gdk/gdkwayland.h>
#include <string.h>
#include "xdg-output-unstable-v1-client-protocol.h"

static struct zxdg_output_manager_v1 *manager;
static gboolean looked;

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    (void)data;
    if (manager || strcmp(interface, zxdg_output_manager_v1_interface.name) != 0 || version < 2) return;
    manager = wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, MIN(version, 3));
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static void logical_position(void *data, struct zxdg_output_v1 *output, int32_t x, int32_t y) {
    (void)data; (void)output; (void)x; (void)y;
}
static void logical_size(void *data, struct zxdg_output_v1 *output, int32_t w, int32_t h) {
    (void)data; (void)output; (void)w; (void)h;
}
static void done(void *data, struct zxdg_output_v1 *output) {
    (void)data; (void)output;
}
static void name(void *data, struct zxdg_output_v1 *output, const char *text) {
    (void)output;
    g_object_set_data_full(G_OBJECT(data), "fg-connector", g_strdup(text), g_free);
}
static void description(void *data, struct zxdg_output_v1 *output, const char *text) {
    (void)data; (void)output; (void)text;
}

static const struct zxdg_output_v1_listener output_listener = {
    logical_position, logical_size, done, name, description,
};

const char *fg_monitor_connector(GdkMonitor *monitor) {
    GdkDisplay *display = gdk_monitor_get_display(monitor);
    if (!GDK_IS_WAYLAND_DISPLAY(display)) return gdk_monitor_get_model(monitor);
    const char *known = g_object_get_data(G_OBJECT(monitor), "fg-connector");
    if (known) return known;
    struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
    if (!looked) {
        looked = TRUE;
        struct wl_registry *registry = wl_display_get_registry(wl);
        wl_registry_add_listener(registry, &registry_listener, NULL);
        wl_display_roundtrip(wl);
    }
    struct wl_output *output = gdk_wayland_monitor_get_wl_output(monitor);
    if (!manager || !output) return gdk_monitor_get_model(monitor);
    struct zxdg_output_v1 *xdg = zxdg_output_manager_v1_get_xdg_output(manager, output);
    zxdg_output_v1_add_listener(xdg, &output_listener, monitor);
    wl_display_roundtrip(wl);
    zxdg_output_v1_destroy(xdg);
    known = g_object_get_data(G_OBJECT(monitor), "fg-connector");
    return known ? known : gdk_monitor_get_model(monitor);
}
