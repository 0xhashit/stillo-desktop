/* Freezing the screens: wlr-screencopy on Wayland, the root window on Xorg. Also where the windows are. */
#define _GNU_SOURCE
#include "shot.h"
#include <cairo-xlib.h>
#include <math.h>
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>
#include <string.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include "stillo-window-list-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

bool shot_is_wayland(void) {
    return GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default());
}

GdkRectangle shot_rect_intersect(GdkRectangle a, GdkRectangle b) {
    GdkRectangle out = {0};
    if (!gdk_rectangle_intersect(&a, &b, &out)) out = (GdkRectangle){0};
    return out;
}

static void screen_free(gpointer data) {
    ShotScreen *s = data;
    if (s->image) cairo_surface_destroy(s->image);
    g_free(s->name);
    g_free(s);
}

static void window_clear(gpointer data) {
    g_free(((ShotWindow *)data)->title);
}

static ShotCapture *capture_new(void) {
    ShotCapture *c = g_new0(ShotCapture, 1);
    c->screens = g_ptr_array_new_with_free_func(screen_free);
    c->windows = g_array_new(FALSE, TRUE, sizeof(ShotWindow));
    g_array_set_clear_func(c->windows, window_clear);
    return c;
}

void shot_capture_free(ShotCapture *c) {
    if (!c) return;
    g_ptr_array_unref(c->screens);
    g_array_unref(c->windows);
    g_free(c);
}

ShotScreen *shot_capture_screen_at(ShotCapture *c, int x, int y) {
    for (guint i = 0; i < c->screens->len; ++i) {
        ShotScreen *s = c->screens->pdata[i];
        if (x >= s->geo.x && y >= s->geo.y && x < s->geo.x + s->geo.width && y < s->geo.y + s->geo.height) return s;
    }
    return c->screens->len ? c->screens->pdata[0] : NULL;
}

cairo_surface_t *shot_capture_crop(ShotCapture *c, GdkRectangle box) {
    double scale = 1;
    for (guint i = 0; i < c->screens->len; ++i) {
        ShotScreen *s = c->screens->pdata[i];
        if (shot_rect_intersect(s->geo, box).width > 0 && s->scale > scale) scale = s->scale;
    }
    int w = MAX(1, (int)ceil(box.width * scale)), h = MAX(1, (int)ceil(box.height * scale));
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    cairo_t *cr = cairo_create(out);
    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_paint(cr);
    cairo_scale(cr, scale, scale);
    for (guint i = 0; i < c->screens->len; ++i) {
        ShotScreen *s = c->screens->pdata[i];
        GdkRectangle part = shot_rect_intersect(s->geo, box);
        if (part.width <= 0 || !s->image) continue;
        cairo_save(cr);
        cairo_rectangle(cr, part.x - box.x, part.y - box.y, part.width, part.height);
        cairo_clip(cr);
        cairo_set_source_surface(cr, s->image, s->geo.x - box.x, s->geo.y - box.y);
        if (s->scale == scale) cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    cairo_destroy(cr);
    cairo_surface_set_device_scale(out, scale, scale);
    return out;
}

/* ---- Wayland ---- */

typedef struct WlOutput {
    struct wl_output *output;
    struct zxdg_output_v1 *xdg;
    struct zwlr_screencopy_frame_v1 *frame;
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    uint32_t format, width, height, stride;
    int lx, ly, lw, lh;
    int32_t transform;
    bool y_invert, have_buffer, copied, done, failed;
    char *name;
} WlOutput;

typedef struct {
    struct wl_display *display;
    struct wl_shm *shm;
    struct zxdg_output_manager_v1 *xdg_manager;
    struct zwlr_screencopy_manager_v1 *copier;
    uint32_t copier_version;
    struct stillo_window_list_v1 *list;
    GPtrArray *outputs;
    ShotCapture *capture;
    bool listed;
} Wl;

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                         int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
    ((WlOutput *)data)->transform = transform;
}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
    (void)d; (void)o; (void)f; (void)w; (void)h; (void)r;
}
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t s) { (void)d; (void)o; (void)s; }
static void out_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    WlOutput *out = data;
    if (!out->name) out->name = g_strdup(name);
}
static void out_description(void *d, struct wl_output *o, const char *s) { (void)d; (void)o; (void)s; }
static const struct wl_output_listener output_listener = {
    out_geometry, out_mode, out_done, out_scale, out_name, out_description,
};

static void xdg_position(void *data, struct zxdg_output_v1 *x, int32_t px, int32_t py) {
    (void)x;
    WlOutput *o = data;
    o->lx = px;
    o->ly = py;
}
static void xdg_size(void *data, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
    (void)x;
    WlOutput *o = data;
    o->lw = w;
    o->lh = h;
}
static void xdg_done(void *d, struct zxdg_output_v1 *x) { (void)d; (void)x; }
static void xdg_name(void *data, struct zxdg_output_v1 *x, const char *name) {
    (void)x;
    WlOutput *o = data;
    g_free(o->name);
    o->name = g_strdup(name);
}
static void xdg_description(void *d, struct zxdg_output_v1 *x, const char *s) { (void)d; (void)x; (void)s; }
static const struct zxdg_output_v1_listener xdg_listener = {
    xdg_position, xdg_size, xdg_done, xdg_name, xdg_description,
};

static Wl *wl_state;  /* the capture in progress; frames know their output through user data */

static void copy_frame(WlOutput *o) {
    if (o->copied || !o->have_buffer) return;
    o->copied = true;
    o->size = (size_t)o->stride * o->height;
    int fd = memfd_create("stillo-screenshot", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)o->size) < 0) {
        if (fd >= 0) close(fd);
        o->failed = true;
        return;
    }
    o->data = mmap(NULL, o->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (o->data == MAP_FAILED) {
        o->data = NULL;
        close(fd);
        o->failed = true;
        return;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(wl_state->shm, fd, (int32_t)o->size);
    o->buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)o->width, (int32_t)o->height, (int32_t)o->stride, o->format);
    wl_shm_pool_destroy(pool);
    close(fd);
    zwlr_screencopy_frame_v1_copy(o->frame, o->buffer);
}

/* The shm formats screencopy may offer. NVIDIA's GLES renderer reads back 24-bit BGR888, others 8888 or 10-bit. */
static int format_bytes(uint32_t f) {
    switch (f) {
    case WL_SHM_FORMAT_XRGB8888: case WL_SHM_FORMAT_ARGB8888: case WL_SHM_FORMAT_XBGR8888: case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_RGBX8888: case WL_SHM_FORMAT_RGBA8888: case WL_SHM_FORMAT_BGRX8888: case WL_SHM_FORMAT_BGRA8888:
    case WL_SHM_FORMAT_XRGB2101010: case WL_SHM_FORMAT_ARGB2101010: case WL_SHM_FORMAT_XBGR2101010:
    case WL_SHM_FORMAT_ABGR2101010:
        return 4;
    case WL_SHM_FORMAT_RGB888: case WL_SHM_FORMAT_BGR888:
        return 3;
    default:
        return 0;
    }
}
static bool format_supported(uint32_t f) { return format_bytes(f) != 0; }

/* One pixel of a screencopy buffer as cairo's native 0xRRGGBB. */
static inline uint32_t pixel_rgb(uint32_t format, const unsigned char *p) {
    uint32_t v;
    switch (format) {
    case WL_SHM_FORMAT_RGB888: return (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];   /* bytes B,G,R */
    case WL_SHM_FORMAT_BGR888: return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];   /* bytes R,G,B */
    default: break;
    }
    memcpy(&v, p, 4);
    switch (format) {
    case WL_SHM_FORMAT_XBGR8888: case WL_SHM_FORMAT_ABGR8888:
        return (v & 0xff) << 16 | (v & 0xff00) | ((v >> 16) & 0xff);
    case WL_SHM_FORMAT_RGBX8888: case WL_SHM_FORMAT_RGBA8888:
        return v >> 8;
    case WL_SHM_FORMAT_BGRX8888: case WL_SHM_FORMAT_BGRA8888:
        return (v >> 8 & 0xff) << 16 | (v >> 16 & 0xff) << 8 | v >> 24;
    case WL_SHM_FORMAT_XRGB2101010: case WL_SHM_FORMAT_ARGB2101010:
        return (v >> 22 & 0xff) << 16 | (v >> 12 & 0xff) << 8 | (v >> 2 & 0xff);
    case WL_SHM_FORMAT_XBGR2101010: case WL_SHM_FORMAT_ABGR2101010:
        return (v >> 2 & 0xff) << 16 | (v >> 12 & 0xff) << 8 | (v >> 22 & 0xff);
    default:
        return v & 0xffffff;
    }
}

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t format, uint32_t w, uint32_t h,
                         uint32_t stride) {
    (void)f;
    WlOutput *o = data;
    if (o->have_buffer || !format_supported(format)) return;
    o->format = format;
    o->width = w;
    o->height = h;
    o->stride = stride;
    o->have_buffer = true;
    if (wl_state->copier_version < 3) copy_frame(o);
}
static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {
    (void)f;
    ((WlOutput *)data)->y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}
static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns) {
    (void)f; (void)hi; (void)lo; (void)ns;
    ((WlOutput *)data)->done = true;
}
static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *f) {
    (void)f;
    WlOutput *o = data;
    o->failed = o->done = true;
}
static void frame_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void frame_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h) {
    (void)d; (void)f; (void)fmt; (void)w; (void)h;
}
static void frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *f) {
    (void)f;
    WlOutput *o = data;
    if (!o->have_buffer) o->failed = o->done = true;
    else copy_frame(o);
}
static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    frame_buffer, frame_flags, frame_ready, frame_failed, frame_damage, frame_dmabuf, frame_buffer_done,
};

static void list_window(void *data, struct stillo_window_list_v1 *l, int32_t x, int32_t y, int32_t w, int32_t h,
                        uint32_t focused, const char *title, const char *app_id) {
    (void)l; (void)app_id;
    Wl *wl = data;
    if (w <= 0 || h <= 0) return;
    ShotWindow win = {{x, y, w, h}, focused != 0, g_strdup(title && *title ? title : app_id)};
    g_array_append_val(wl->capture->windows, win);
}
static void list_pointer(void *data, struct stillo_window_list_v1 *l, int32_t x, int32_t y) {
    (void)l;
    Wl *wl = data;
    wl->capture->pointer_x = x;
    wl->capture->pointer_y = y;
    wl->capture->pointer_known = true;
}
static void list_done(void *data, struct stillo_window_list_v1 *l) {
    (void)l;
    ((Wl *)data)->listed = true;
}
static const struct stillo_window_list_v1_listener list_listener = {list_window, list_pointer, list_done};

static void registry_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    Wl *wl = data;
    if (strcmp(iface, wl_output_interface.name) == 0) {
        WlOutput *o = g_new0(WlOutput, 1);
        o->output = wl_registry_bind(r, name, &wl_output_interface, MIN(version, 4));
        wl_output_add_listener(o->output, &output_listener, o);
        g_ptr_array_add(wl->outputs, o);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        wl->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
        wl->xdg_manager = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, MIN(version, 3));
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        wl->copier_version = MIN(version, 3);
        wl->copier = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface, wl->copier_version);
    } else if (strcmp(iface, stillo_window_list_v1_interface.name) == 0) {
        wl->list = wl_registry_bind(r, name, &stillo_window_list_v1_interface, 1);
        stillo_window_list_v1_add_listener(wl->list, &list_listener, wl);
    }
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

/* Turns a screencopy buffer into a cairo surface of the output's logical box. */
static cairo_surface_t *wl_output_image(WlOutput *o, double *scale) {
    cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_RGB24, (int)o->width, (int)o->height);
    unsigned char *dst = cairo_image_surface_get_data(img);
    int dst_stride = cairo_image_surface_get_stride(img);
    bool direct = o->format == WL_SHM_FORMAT_XRGB8888 || o->format == WL_SHM_FORMAT_ARGB8888;
    int bpp = format_bytes(o->format);
    for (uint32_t y = 0; y < o->height; ++y) {
        const unsigned char *src = (const unsigned char *)o->data + (size_t)(o->y_invert ? o->height - 1 - y : y) * o->stride;
        uint32_t *row = (uint32_t *)(dst + (size_t)y * dst_stride);
        if (direct) memcpy(row, src, o->width * 4);
        else
            for (uint32_t x = 0; x < o->width; ++x) row[x] = pixel_rgb(o->format, src + (size_t)x * bpp);
    }
    cairo_surface_mark_dirty(img);
    int lw = o->lw > 0 ? o->lw : (int)o->width, lh = o->lh > 0 ? o->lh : (int)o->height;
    double sx = (double)o->width / lw, sy = (double)o->height / lh;
    if (o->transform == WL_OUTPUT_TRANSFORM_NORMAL && fabs(sx - sy) < 0.01) {
        *scale = sx;
        cairo_surface_set_device_scale(img, sx, sy);
        return img;
    }
    /* Rotated or flipped outputs: turn the buffer upright into the logical box. */
    bool turned = o->transform & 1;
    double s = turned ? (double)o->height / lw : sx;
    int pw = (int)ceil(lw * s), ph = (int)ceil(lh * s);
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, pw, ph);
    cairo_t *cr = cairo_create(out);
    cairo_translate(cr, pw / 2., ph / 2.);
    if (o->transform >= WL_OUTPUT_TRANSFORM_FLIPPED) cairo_scale(cr, -1, 1);
    cairo_rotate(cr, -(o->transform & 3) * G_PI / 2);
    cairo_set_source_surface(cr, img, -(double)o->width / 2, -(double)o->height / 2);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(img);
    *scale = s;
    cairo_surface_set_device_scale(out, s, s);
    return out;
}

static void wl_output_free(gpointer data) {
    WlOutput *o = data;
    if (o->frame) zwlr_screencopy_frame_v1_destroy(o->frame);
    if (o->buffer) wl_buffer_destroy(o->buffer);
    if (o->data) munmap(o->data, o->size);
    if (o->xdg) zxdg_output_v1_destroy(o->xdg);
    if (o->output) wl_output_destroy(o->output);
    g_free(o->name);
    g_free(o);
}

static ShotCapture *capture_wayland(bool pointer, GError **error) {
    Wl wl = {0};
    wl.display = wl_display_connect(NULL);
    if (!wl.display) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not connect to the Wayland display.");
        return NULL;
    }
    wl.outputs = g_ptr_array_new_with_free_func(wl_output_free);
    wl.capture = capture_new();
    wl_state = &wl;
    struct wl_registry *registry = wl_display_get_registry(wl.display);
    wl_registry_add_listener(registry, &registry_listener, &wl);
    wl_display_roundtrip(wl.display);
    ShotCapture *c = wl.capture;
    if (!wl.copier || !wl.shm) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The compositor does not offer screen capture.");
        goto fail;
    }
    for (guint i = 0; wl.xdg_manager && i < wl.outputs->len; ++i) {
        WlOutput *o = wl.outputs->pdata[i];
        o->xdg = zxdg_output_manager_v1_get_xdg_output(wl.xdg_manager, o->output);
        zxdg_output_v1_add_listener(o->xdg, &xdg_listener, o);
    }
    if (wl.list) stillo_window_list_v1_list(wl.list);
    wl_display_roundtrip(wl.display);
    for (guint i = 0; i < wl.outputs->len; ++i) {
        WlOutput *o = wl.outputs->pdata[i];
        o->frame = zwlr_screencopy_manager_v1_capture_output(wl.copier, pointer, o->output);
        zwlr_screencopy_frame_v1_add_listener(o->frame, &frame_listener, o);
    }
    /* A screen that never sends its frame must not hang the tool: give up on it after a few seconds. */
    gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    for (;;) {
        bool waiting = false;
        for (guint i = 0; i < wl.outputs->len; ++i) waiting |= !((WlOutput *)wl.outputs->pdata[i])->done;
        if (!waiting) break;
        while (wl_display_prepare_read(wl.display) != 0) wl_display_dispatch_pending(wl.display);
        wl_display_flush(wl.display);
        int left = (int)((deadline - g_get_monotonic_time()) / 1000);
        struct pollfd pfd = {wl_display_get_fd(wl.display), POLLIN, 0};
        if (left <= 0 || poll(&pfd, 1, left) <= 0) {
            wl_display_cancel_read(wl.display);
            for (guint i = 0; i < wl.outputs->len; ++i) {
                WlOutput *o = wl.outputs->pdata[i];
                if (!o->done) {
                    g_printerr("stillo-screenshot: %s sent no frame in time\n", o->name ? o->name : "a screen");
                    o->failed = o->done = true;
                }
            }
            break;
        }
        if (wl_display_read_events(wl.display) < 0 || wl_display_dispatch_pending(wl.display) < 0) break;
    }
    /* Order the screens like GDK's monitors, matched by logical position. */
    GdkDisplay *gdk = gdk_display_get_default();
    for (int m = 0; m < gdk_display_get_n_monitors(gdk); ++m) {
        GdkRectangle geo;
        gdk_monitor_get_geometry(gdk_display_get_monitor(gdk, m), &geo);
        WlOutput *match = NULL;
        for (guint i = 0; i < wl.outputs->len && !match; ++i) {
            WlOutput *o = wl.outputs->pdata[i];
            if (o->lx == geo.x && o->ly == geo.y) match = o;
        }
        if (!match && (guint)m < wl.outputs->len) match = wl.outputs->pdata[m];
        ShotScreen *s = g_new0(ShotScreen, 1);
        s->geo = geo;
        s->scale = 1;
        if (match && !match->failed && match->data) s->image = wl_output_image(match, &s->scale);
        if (match) s->name = g_strdup(match->name);
        g_ptr_array_add(c->screens, s);
    }
    bool any = false;
    for (guint i = 0; i < c->screens->len; ++i) any |= ((ShotScreen *)c->screens->pdata[i])->image != NULL;
    if (!any) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The compositor could not copy the screen.");
        goto fail;
    }
    goto done;
fail:
    shot_capture_free(c);
    c = NULL;
done:
    g_ptr_array_unref(wl.outputs);
    if (wl.list) stillo_window_list_v1_destroy(wl.list);
    if (wl.copier) zwlr_screencopy_manager_v1_destroy(wl.copier);
    if (wl.xdg_manager) zxdg_output_manager_v1_destroy(wl.xdg_manager);
    if (wl.shm) wl_shm_destroy(wl.shm);
    wl_registry_destroy(registry);
    wl_display_disconnect(wl.display);
    wl_state = NULL;
    return c;
}

/* ---- Xorg ---- */

static unsigned char *x_property(Display *dpy, Window w, Atom prop, Atom type, unsigned long *count) {
    Atom actual;
    int format;
    unsigned long n = 0, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, w, prop, 0, 1024, False, type, &actual, &format, &n, &after, &data) != Success ||
        actual == None) {
        if (data) XFree(data);
        return NULL;
    }
    if (count) *count = n;
    return data;
}

static Window x_find_client(Display *dpy, Window w, Atom wm_state, int depth) {
    unsigned long n;
    unsigned char *state = x_property(dpy, w, wm_state, AnyPropertyType, &n);
    if (state) {
        XFree(state);
        return w;
    }
    if (depth <= 0) return None;
    Window root, parent, *children = NULL;
    unsigned int count = 0;
    Window found = None;
    if (XQueryTree(dpy, w, &root, &parent, &children, &count)) {
        for (unsigned int i = 0; i < count && !found; ++i) found = x_find_client(dpy, children[i], wm_state, depth - 1);
        if (children) XFree(children);
    }
    return found;
}

static char *x_title(Display *dpy, Window w) {
    Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    unsigned long n = 0;
    unsigned char *name = x_property(dpy, w, XInternAtom(dpy, "_NET_WM_NAME", False), utf8, &n);
    if (!name) name = x_property(dpy, w, XA_WM_NAME, AnyPropertyType, &n);
    char *title = name ? g_strndup((const char *)name, n) : g_strdup("");
    if (name) XFree(name);
    return title;
}

static bool x_skipped_type(Display *dpy, Window client) {
    unsigned long n = 0;
    Atom *types = (Atom *)x_property(dpy, client, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, &n);
    if (!types) return false;
    static const char *const skipped[] = {"_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_DESKTOP",
                                          "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_WINDOW_TYPE_TOOLTIP",
                                          "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU"};
    bool skip = false;
    for (unsigned long i = 0; i < n && !skip; ++i)
        for (size_t k = 0; k < G_N_ELEMENTS(skipped); ++k)
            if (types[i] == XInternAtom(dpy, skipped[k], False)) skip = true;
    XFree(types);
    return skip;
}

static void x_windows(ShotCapture *c, Display *dpy, Window root, int scale) {
    Atom wm_state = XInternAtom(dpy, "WM_STATE", False);
    unsigned long n = 0;
    Window active = None;
    Window *act = (Window *)x_property(dpy, root, XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False), XA_WINDOW, &n);
    if (act) {
        if (n) active = act[0];
        XFree(act);
    }
    Window r, parent, *children = NULL;
    unsigned int count = 0;
    if (!XQueryTree(dpy, root, &r, &parent, &children, &count)) return;
    for (unsigned int i = count; i-- > 0;) {  /* topmost first */
        XWindowAttributes a;
        if (!XGetWindowAttributes(dpy, children[i], &a) || a.map_state != IsViewable || a.override_redirect) continue;
        Window client = x_find_client(dpy, children[i], wm_state, 3);
        if (!client || x_skipped_type(dpy, client)) continue;
        GdkRectangle box = {a.x, a.y, a.width + 2 * a.border_width, a.height + 2 * a.border_width};
        /* GTK windows draw their own shadow: use the window inside it. */
        unsigned long m = 0;
        long *extents = (long *)x_property(dpy, client, XInternAtom(dpy, "_GTK_FRAME_EXTENTS", False), XA_CARDINAL, &m);
        if (extents && m == 4) {
            XWindowAttributes ca;
            int cx = 0, cy = 0;
            Window child;
            if (XGetWindowAttributes(dpy, client, &ca) && XTranslateCoordinates(dpy, client, root, 0, 0, &cx, &cy, &child))
                box = (GdkRectangle){cx + (int)extents[0], cy + (int)extents[2],
                                     ca.width - (int)(extents[0] + extents[1]), ca.height - (int)(extents[2] + extents[3])};
        }
        if (extents) XFree(extents);
        if (box.width < 8 || box.height < 8) continue;
        ShotWindow w = {{box.x / scale, box.y / scale, box.width / scale, box.height / scale}, client == active,
                        x_title(dpy, client)};
        g_array_append_val(c->windows, w);
    }
    if (children) XFree(children);
}

static ShotCapture *capture_x11(GError **error) {
    GdkDisplay *gdk = gdk_display_get_default();
    Display *dpy = GDK_DISPLAY_XDISPLAY(gdk);
    Window root = DefaultRootWindow(dpy);
    int scale = gdk_monitor_get_scale_factor(gdk_display_get_monitor(gdk, 0));
    if (scale < 1) scale = 1;
    XWindowAttributes ra;
    XGetWindowAttributes(dpy, root, &ra);
    cairo_surface_t *xs = cairo_xlib_surface_create(dpy, root, ra.visual, ra.width, ra.height);
    if (cairo_surface_status(xs) != CAIRO_STATUS_SUCCESS) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not read the screen.");
        cairo_surface_destroy(xs);
        return NULL;
    }
    ShotCapture *c = capture_new();
    for (int m = 0; m < gdk_display_get_n_monitors(gdk); ++m) {
        ShotScreen *s = g_new0(ShotScreen, 1);
        gdk_monitor_get_geometry(gdk_display_get_monitor(gdk, m), &s->geo);
        s->scale = scale;
        s->image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, s->geo.width * scale, s->geo.height * scale);
        cairo_t *cr = cairo_create(s->image);
        cairo_set_source_surface(cr, xs, -s->geo.x * scale, -s->geo.y * scale);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_set_device_scale(s->image, scale, scale);
        g_ptr_array_add(c->screens, s);
    }
    cairo_surface_destroy(xs);
    x_windows(c, dpy, root, scale);
    Window rr, cw;
    int rx, ry, wx, wy;
    unsigned int mask;
    if (XQueryPointer(dpy, root, &rr, &cw, &rx, &ry, &wx, &wy, &mask)) {
        c->pointer_x = rx / scale;
        c->pointer_y = ry / scale;
        c->pointer_known = true;
    }
    return c;
}

ShotCapture *shot_capture_take(bool pointer, GError **error) {
    gdk_display_sync(gdk_display_get_default());
    return shot_is_wayland() ? capture_wayland(pointer, error) : capture_x11(error);
}
