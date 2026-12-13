/* Clipboard bridge for phone clipboard sync on Wayland. Valent runs through Xwayland, but wlroots hands the
 * Wayland clipboard to X11 clients only while an X11 window has the focus, so Valent would neither see
 * what is copied in Wayland apps nor be able to paste the phone's clipboard into them. While a connected
 * phone has clipboard sync on, the shell copies plain text between the two: it watches the Wayland
 * clipboard through ext-data-control and owns CLIPBOARD on Xwayland with that text, and it watches
 * CLIPBOARD on Xwayland with XFixes and offers new X11 text to Wayland through ext-data-control.
 * Only text crosses; the same text never crosses twice, so the two sides settle. Off, nothing listens. */
#define _GNU_SOURCE
#include "phone.h"
#include "shell.h"

#include <gdk/gdkwayland.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "ext-data-control-v1-client-protocol.h"

#define MAX_TEXT (4 * 1024 * 1024)

static struct ext_data_control_manager_v1 *manager;
static struct ext_data_control_device_v1 *device;
static struct ext_data_control_source_v1 *source; /* ours, while it holds the Wayland clipboard */
static struct wl_seat *seat;
static gboolean active;
static char *last;       /* the text last carried across, in either direction */
static char *x_text;     /* what we serve as the X11 CLIPBOARD owner */
static GPtrArray *watched; /* Valent clipboard settings of the phones, to notice sync being turned on */

static Display *xd;
static Window xwin;
static Atom a_clipboard, a_targets, a_utf8, a_text, a_plain, a_incr, a_prop;
static int xfixes_event;
static guint x_watch;

static void from_wayland(char *text);
static void from_x(char *text);

static gboolean carried(const char *text) {
    if (!text || !*text || strlen(text) > MAX_TEXT) return TRUE;
    if (g_strcmp0(text, last) == 0) return TRUE;
    g_free(last);
    last = g_strdup(text);
    return FALSE;
}

/* ---- Wayland: ext-data-control ---- */

typedef struct {
    gboolean text, utf8;
} OfferMimes;

static void offer_mime(void *data, struct ext_data_control_offer_v1 *offer, const char *mime) {
    (void)offer;
    OfferMimes *m = data;
    if (g_str_equal(mime, "text/plain;charset=utf-8") || g_str_equal(mime, "UTF8_STRING")) m->utf8 = TRUE;
    if (g_str_equal(mime, "text/plain") || g_str_equal(mime, "TEXT") || g_str_equal(mime, "STRING")) m->text = TRUE;
}

static const struct ext_data_control_offer_v1_listener offer_listener = {offer_mime};

static void device_offer(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)data; (void)dev;
    ext_data_control_offer_v1_add_listener(offer, &offer_listener, g_new0(OfferMimes, 1));
}

static void offer_free(struct ext_data_control_offer_v1 *offer) {
    g_free(wl_proxy_get_user_data((struct wl_proxy *)offer));
    ext_data_control_offer_v1_destroy(offer);
}

static void read_done(GObject *stream, GAsyncResult *result, gpointer data) {
    GByteArray *bytes = data;
    GError *error = NULL;
    GBytes *chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(stream), result, &error);
    gsize n = chunk ? g_bytes_get_size(chunk) : 0;
    if (n && bytes->len + n <= MAX_TEXT) {
        g_byte_array_append(bytes, g_bytes_get_data(chunk, NULL), n);
        g_bytes_unref(chunk);
        g_input_stream_read_bytes_async(G_INPUT_STREAM(stream), 65536, G_PRIORITY_DEFAULT, NULL, read_done, bytes);
        return;
    }
    if (chunk) g_bytes_unref(chunk);
    g_clear_error(&error);
    g_byte_array_append(bytes, (const guint8 *)"", 1);
    char *text = (char *)g_byte_array_free(bytes, FALSE);
    if (n == 0 && g_utf8_validate(text, -1, NULL)) from_wayland(text);
    g_free(text);
    g_object_unref(stream);
}

static void device_selection(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)data; (void)dev;
    if (!offer) return;
    OfferMimes *m = wl_proxy_get_user_data((struct wl_proxy *)offer);
    if (m->utf8 || m->text) { /* our own source comes back too: carried() drops its known text */
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) == 0) {
            ext_data_control_offer_v1_receive(offer, m->utf8 ? "text/plain;charset=utf-8" : "text/plain", fds[1]);
            close(fds[1]);
            GInputStream *in = g_unix_input_stream_new(fds[0], TRUE);
            g_input_stream_read_bytes_async(in, 65536, G_PRIORITY_DEFAULT, NULL, read_done, g_byte_array_new());
        }
    }
    offer_free(offer);
}

static void device_primary(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *offer) {
    (void)data; (void)dev;
    if (offer) offer_free(offer);
}

static void device_finished(void *data, struct ext_data_control_device_v1 *dev) {
    (void)data;
    ext_data_control_device_v1_destroy(dev);
    if (device == dev) device = NULL;
}

static const struct ext_data_control_device_v1_listener device_listener = {device_offer, device_selection,
                                                                           device_finished, device_primary};

static void source_send(void *data, struct ext_data_control_source_v1 *src, const char *mime, int32_t fd) {
    (void)src; (void)mime;
    const char *text = data;
    GOutputStream *out = g_unix_output_stream_new(fd, TRUE);
    g_output_stream_write_all(out, text, strlen(text), NULL, NULL, NULL); /* small, and the reader is waiting */
    g_object_unref(out);
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *src) {
    g_free(data);
    ext_data_control_source_v1_destroy(src);
    if (source == src) source = NULL;
}

static const struct ext_data_control_source_v1_listener source_listener = {source_send, source_cancelled};

static void wayland_offer_text(const char *text) {
    g_debug("phone clipboard: offering to Wayland (device %p)", (void *)device);
    if (!manager || !device) return;
    struct ext_data_control_source_v1 *src = ext_data_control_manager_v1_create_data_source(manager);
    const char *mimes[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"};
    for (guint i = 0; i < G_N_ELEMENTS(mimes); i++) ext_data_control_source_v1_offer(src, mimes[i]);
    ext_data_control_source_v1_add_listener(src, &source_listener, g_strdup(text));
    ext_data_control_device_v1_set_selection(device, src);
    source = src; /* cancelled clears it once something else is copied */
}

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *iface, uint32_t version) {
    (void)data; (void)version;
    if (g_str_equal(iface, ext_data_control_manager_v1_interface.name))
        manager = wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1);
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

/* ---- X11: CLIPBOARD on Xwayland ---- */

static void x_serve(XSelectionRequestEvent *req) {
    XSelectionEvent reply = {.type = SelectionNotify, .display = req->display, .requestor = req->requestor,
                             .selection = req->selection, .target = req->target, .property = None, .time = req->time};
    Atom property = req->property ? req->property : req->target;
    if (req->target == a_targets) {
        Atom targets[] = {a_targets, a_utf8, a_plain, a_text, XA_STRING};
        XChangeProperty(xd, req->requestor, property, XA_ATOM, 32, PropModeReplace, (unsigned char *)targets,
                        G_N_ELEMENTS(targets));
        reply.property = property;
    } else if (x_text && (req->target == a_utf8 || req->target == a_plain || req->target == a_text ||
                          req->target == XA_STRING)) {
        XChangeProperty(xd, req->requestor, property, req->target == a_text ? a_utf8 : req->target, 8,
                        PropModeReplace, (unsigned char *)x_text, (int)strlen(x_text));
        reply.property = property;
    }
    XSendEvent(xd, req->requestor, False, 0, (XEvent *)&reply);
}

static void x_received(void) {
    Atom type;
    int format;
    unsigned long count, after;
    unsigned char *value = NULL;
    if (XGetWindowProperty(xd, xwin, a_prop, 0, MAX_TEXT / 4, True, AnyPropertyType, &type, &format, &count, &after,
                           &value) != Success)
        return;
    while (value && count && value[count - 1] == '\0') count--; /* some owners count the terminator */
    if (value && type != a_incr && format == 8 && g_utf8_validate((char *)value, (gssize)count, NULL)) {
        char *text = g_strndup((char *)value, count);
        from_x(text);
        g_free(text);
    }
    if (value) XFree(value);
}

static gboolean x_events(int fd, GIOCondition condition, gpointer data) {
    (void)fd; (void)condition; (void)data;
    while (xd && XPending(xd)) {
        XEvent e;
        XNextEvent(xd, &e);
        if (e.type == xfixes_event + XFixesSelectionNotify) {
            XFixesSelectionNotifyEvent *n = (XFixesSelectionNotifyEvent *)&e;
            if (active && n->owner != None && n->owner != xwin)
                XConvertSelection(xd, a_clipboard, a_utf8, a_prop, xwin, n->selection_timestamp);
        } else if (e.type == SelectionNotify && e.xselection.property != None) {
            x_received();
        } else if (e.type == SelectionRequest) {
            x_serve(&e.xselectionrequest);
        }
    }
    if (xd) XFlush(xd);
    return G_SOURCE_CONTINUE;
}

static gboolean x_open(void) {
    if (xd) return TRUE;
    const char *name = g_getenv("DISPLAY");
    int error_base;
    if (!name || !*name || !(xd = XOpenDisplay(name))) return FALSE;
    if (!XFixesQueryExtension(xd, &xfixes_event, &error_base)) {
        XCloseDisplay(xd);
        xd = NULL;
        return FALSE;
    }
    xwin = XCreateSimpleWindow(xd, DefaultRootWindow(xd), -10, -10, 1, 1, 0, 0, 0);
    a_clipboard = XInternAtom(xd, "CLIPBOARD", False);
    a_targets = XInternAtom(xd, "TARGETS", False);
    a_utf8 = XInternAtom(xd, "UTF8_STRING", False);
    a_text = XInternAtom(xd, "TEXT", False);
    a_plain = XInternAtom(xd, "text/plain;charset=utf-8", False);
    a_incr = XInternAtom(xd, "INCR", False);
    a_prop = XInternAtom(xd, "STILLO_PHONE_CLIPBOARD", False);
    XFixesSelectSelectionInput(xd, xwin, a_clipboard, XFixesSetSelectionOwnerNotifyMask);
    XFlush(xd);
    x_watch = g_unix_fd_add(ConnectionNumber(xd), G_IO_IN, x_events, NULL);
    return TRUE;
}

/* ---- Crossing ---- */

static void from_wayland(char *text) {
    g_debug("phone clipboard: Wayland text, %zu bytes", strlen(text));
    if (!active || carried(text) || !xd) return;
    g_free(x_text);
    x_text = g_strdup(text);
    XSetSelectionOwner(xd, a_clipboard, xwin, CurrentTime);
    XFlush(xd);
}

static void from_x(char *text) {
    g_debug("phone clipboard: X11 text, %zu bytes", strlen(text));
    if (!active || carried(text)) return;
    wayland_offer_text(text);
}

/* ---- When it runs ---- */

static gboolean sync_wanted(void) {
    GPtrArray *all = fg_phone_devices();
    gboolean wanted = FALSE;
    g_ptr_array_set_size(watched, 0);
    for (guint i = 0; i < all->len; i++) {
        const FgPhone *p = g_ptr_array_index(all, i);
        if (!(p->state & FG_PHONE_PAIRED)) continue;
        GSettings *s = fg_phone_plugin_settings(p, "clipboard", FALSE);
        if (!s) continue;
        g_ptr_array_add(watched, s); /* "changed" below; the array owns it */
        if ((p->state & FG_PHONE_CONNECTED) &&
            (g_settings_get_boolean(s, "auto-push") || g_settings_get_boolean(s, "auto-pull")))
            wanted = TRUE;
    }
    return wanted;
}

static void update(void);

static void settings_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    update();
}

static void update(void) {
    gboolean want = sync_wanted();
    for (guint i = 0; i < watched->len; i++)
        g_signal_connect(g_ptr_array_index(watched, i), "changed", G_CALLBACK(settings_changed), NULL);
    if (want == active) return;
    active = want;
    if (active) {
        if (!x_open()) {
            active = FALSE;
            return;
        }
        if (manager && seat && !device) {
            device = ext_data_control_manager_v1_get_data_device(manager, seat);
            ext_data_control_device_v1_add_listener(device, &device_listener, NULL);
        }
    } else {
        if (device) ext_data_control_device_v1_destroy(device);
        device = NULL;
        if (xd && XGetSelectionOwner(xd, a_clipboard) == xwin) XSetSelectionOwner(xd, a_clipboard, None, CurrentTime);
        if (xd) XFlush(xd);
        g_clear_pointer(&last, g_free);
    }
}

static void phones_changed(gpointer data) {
    (void)data;
    update();
}

void fg_phone_clipboard_init(void) {
    GdkDisplay *display = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(display) || !fg_phone_installed()) return;
    struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
    struct wl_registry *registry = wl_display_get_registry(wl);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(wl);
    GdkSeat *gseat = gdk_display_get_default_seat(display);
    seat = gseat ? gdk_wayland_seat_get_wl_seat(gseat) : NULL;
    if (!manager || !seat) {
        g_message("Phone clipboard sync: the compositor offers no ext-data-control; Wayland apps will not sync");
        return;
    }
    watched = g_ptr_array_new_with_free_func(g_object_unref);
    fg_phone_watch(phones_changed, NULL);
}
