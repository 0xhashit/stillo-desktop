/* Night Light: org.stillo.desktop night-light-enabled warms every display to night-light-temperature (kelvin)
 * through its gamma ramps. Xorg: XRandR CRTC gamma, which stays until it is reset. Wayland: the
 * wlr-gamma-control protocol, whose tables last while the shell holds the control, so turning it off simply
 * lets the controls go and the compositor restores the original tables. A display whose driver has no gamma
 * table (some virtual GPUs) cannot be warmed; fg_night_light_supported() then answers FALSE. */
#define _GNU_SOURCE
#include "shell.h"
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>
#include <X11/extensions/Xrandr.h>
#include <math.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "wlr-gamma-control-unstable-v1-client-protocol.h"

static GSettings *settings;
static gboolean x11, failed_everywhere;
static struct zwlr_gamma_control_manager_v1 *manager;
static GPtrArray *controls; /* Control */

typedef struct {
    GdkMonitor *monitor;
    struct zwlr_gamma_control_v1 *control;
    guint32 size;
    gboolean failed;
} Control;

/* White point of a blackbody at this temperature, scaled so 6500 K is neutral (after Tanner Helland's fit). */
static void white_point(int kelvin, double rgb[3]) {
    double t = CLAMP(kelvin, 1000, 6500) / 100.0;
    double r = 255, g, b;
    g = 99.4708025861 * log(t) - 161.1195681661;
    b = t <= 19 ? 0 : 138.5177312231 * log(t - 10) - 305.0447927307;
    double ref_g = 99.4708025861 * log(65.0) - 161.1195681661, ref_b = 138.5177312231 * log(55.0) - 305.0447927307;
    rgb[0] = r / 255.0;
    rgb[1] = CLAMP(g, 0, 255) / CLAMP(ref_g, 1, 255);
    rgb[2] = CLAMP(b, 0, 255) / CLAMP(ref_b, 1, 255);
    for (int i = 0; i < 3; i++) rgb[i] = CLAMP(rgb[i], 0, 1);
}

static void fill_ramps(guint16 *r, guint16 *g, guint16 *b, guint32 size, gboolean warm) {
    double rgb[3] = {1, 1, 1};
    if (warm) white_point(g_settings_get_int(settings, "night-light-temperature"), rgb);
    for (guint32 i = 0; i < size; i++) {
        double v = size > 1 ? (double)i / (size - 1) * 65535.0 : 65535.0;
        r[i] = (guint16)(v * rgb[0]);
        g[i] = (guint16)(v * rgb[1]);
        b[i] = (guint16)(v * rgb[2]);
    }
}

/* ---- Xorg ---- */

static gboolean apply_x11(gboolean warm) {
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk_display_get_default());
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, DefaultRootWindow(dpy));
    if (!res) return FALSE;
    gboolean any = FALSE;
    for (int c = 0; c < res->ncrtc; c++) {
        int size = XRRGetCrtcGammaSize(dpy, res->crtcs[c]);
        if (size <= 1) continue;
        XRRCrtcGamma *gamma = XRRAllocGamma(size);
        fill_ramps(gamma->red, gamma->green, gamma->blue, size, warm);
        XRRSetCrtcGamma(dpy, res->crtcs[c], gamma);
        XRRFreeGamma(gamma);
        any = TRUE;
    }
    XRRFreeScreenResources(res);
    XFlush(dpy);
    return any;
}

/* ---- Wayland ---- */

static void send_ramps(Control *c) {
    if (!c->control || !c->size || c->failed) return;
    size_t bytes = (size_t)c->size * 3 * sizeof(guint16);
    int fd = memfd_create("stillo-night-light", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, bytes) == 0) {
        guint16 *table = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (table != MAP_FAILED) {
            fill_ramps(table, table + c->size, table + 2 * c->size, c->size, TRUE);
            munmap(table, bytes);
            zwlr_gamma_control_v1_set_gamma(c->control, fd);
        }
    }
    close(fd);
}

static void gamma_size(void *data, struct zwlr_gamma_control_v1 *control, uint32_t size) {
    (void)control;
    Control *c = data;
    c->size = size;
    send_ramps(c);
}

static void gamma_failed(void *data, struct zwlr_gamma_control_v1 *control) {
    (void)control;
    Control *c = data;
    c->failed = TRUE;
}

static const struct zwlr_gamma_control_v1_listener gamma_listener = {gamma_size, gamma_failed};

static void control_free(gpointer data) {
    Control *c = data;
    if (c->control) zwlr_gamma_control_v1_destroy(c->control);
    g_free(c);
}

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    (void)data; (void)version;
    if (!manager && strcmp(interface, zwlr_gamma_control_manager_v1_interface.name) == 0)
        manager = wl_registry_bind(registry, name, &zwlr_gamma_control_manager_v1_interface, 1);
}

static void global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {global, global_remove};

static gboolean apply_wayland(gboolean warm) {
    if (warm && controls->len) { /* a new temperature: rewrite the tables we already hold */
        gboolean any = FALSE;
        for (guint i = 0; i < controls->len; i++) {
            Control *c = g_ptr_array_index(controls, i);
            send_ramps(c);
            any |= c->size > 1 && !c->failed;
        }
        return any;
    }
    g_ptr_array_set_size(controls, 0);
    if (!manager || !warm) return manager != NULL;
    GdkDisplay *display = gdk_display_get_default();
    for (int i = 0; i < gdk_display_get_n_monitors(display); i++) {
        GdkMonitor *monitor = gdk_display_get_monitor(display, i);
        struct wl_output *output = gdk_wayland_monitor_get_wl_output(monitor);
        if (!output) continue;
        Control *c = g_new0(Control, 1);
        c->monitor = monitor;
        c->control = zwlr_gamma_control_manager_v1_get_gamma_control(manager, output);
        zwlr_gamma_control_v1_add_listener(c->control, &gamma_listener, c);
        g_ptr_array_add(controls, c);
    }
    wl_display_roundtrip(gdk_wayland_display_get_wl_display(display));
    wl_display_roundtrip(gdk_wayland_display_get_wl_display(display));
    gboolean any = FALSE;
    for (guint i = 0; i < controls->len; i++) {
        Control *c = g_ptr_array_index(controls, i);
        any |= c->size > 1 && !c->failed;
    }
    return any;
}

static void apply(void) {
    gboolean warm = g_settings_get_boolean(settings, "night-light-enabled");
    gboolean worked = x11 ? apply_x11(warm) : apply_wayland(warm);
    if (warm) failed_everywhere = !worked;
}

static void changed(GSettings *source, const char *key, gpointer data) {
    (void)source; (void)key; (void)data;
    apply();
}

static void monitors_changed(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display; (void)monitor; (void)data;
    if (controls) g_ptr_array_set_size(controls, 0);
    if (g_settings_get_boolean(settings, "night-light-enabled")) apply();
}

gboolean fg_night_light_supported(void) {
    if (!settings) return FALSE;
    if (x11) return !failed_everywhere;
    return manager && !failed_everywhere;
}

void fg_night_light_init(void) {
    if (settings) return;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    gboolean usable = schema && g_settings_schema_has_key(schema, "night-light-enabled");
    if (schema) g_settings_schema_unref(schema);
    if (!usable) return;
    settings = g_settings_new("org.stillo.desktop");
    GdkDisplay *display = gdk_display_get_default();
    x11 = GDK_IS_X11_DISPLAY(display);
    controls = g_ptr_array_new_with_free_func(control_free);
    if (!x11 && GDK_IS_WAYLAND_DISPLAY(display)) {
        struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
        struct wl_registry *registry = wl_display_get_registry(wl);
        wl_registry_add_listener(registry, &registry_listener, NULL);
        wl_display_roundtrip(wl);
    }
    g_signal_connect(settings, "changed::night-light-enabled", G_CALLBACK(changed), NULL);
    g_signal_connect(settings, "changed::night-light-temperature", G_CALLBACK(changed), NULL);
    g_signal_connect(display, "monitor-added", G_CALLBACK(monitors_changed), NULL);
    g_signal_connect(display, "monitor-removed", G_CALLBACK(monitors_changed), NULL);
    apply();
}
