/* Thumbnails for the share picker: windows and screens captured once through ext-image-copy-capture,
 * the same protocol xdg-desktop-portal-wlr streams with. Window names and app ids come from
 * ext-foreign-toplevel-list, matched by the identifier the portal puts in each choice. */
#define _GNU_SOURCE
#include "thumbs.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include <glib-unix.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

typedef struct {
    Thumbs *thumbs;
    struct ext_foreign_toplevel_handle_v1 *handle;
    char *identifier, *title, *app_id;
} Toplevel;

typedef struct {
    Thumbs *thumbs;
    struct wl_output *output;
    uint32_t global;
    char *name, *description, *model;
    int width, height;
} Output;

typedef struct {
    Thumbs *thumbs;
    struct ext_image_capture_source_v1 *source;
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct wl_buffer *buffer;
    void *pixels;
    size_t size;
    int width, height, stride;
    uint32_t formats[8];
    int n_formats;
    uint32_t format;
    int max_w, max_h;
    ThumbDone done;
    gpointer data;
    guint timeout;
    gboolean finished;
} Capture;

struct Thumbs {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_shm *shm;
    struct ext_foreign_toplevel_list_v1 *list;
    struct ext_image_copy_capture_manager_v1 *copy;
    struct ext_output_image_capture_source_manager_v1 *output_sources;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *toplevel_sources;
    GPtrArray *toplevels, *outputs;
    GList *captures;
    guint watch;
};

/* ---- window list ---- */

static void tl_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h) { (void)data; (void)h; }
static void tl_done(void *data, struct ext_foreign_toplevel_handle_v1 *h) { (void)data; (void)h; }
static void tl_title(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *title) {
    (void)h;
    Toplevel *t = data;
    g_free(t->title);
    t->title = g_strdup(title);
}
static void tl_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *app_id) {
    (void)h;
    Toplevel *t = data;
    g_free(t->app_id);
    t->app_id = g_strdup(app_id);
}
static void tl_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *id) {
    (void)h;
    Toplevel *t = data;
    g_free(t->identifier);
    t->identifier = g_strdup(id);
}
static const struct ext_foreign_toplevel_handle_v1_listener toplevel_listener = {
    tl_closed, tl_done, tl_title, tl_app_id, tl_identifier,
};

static void list_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list, struct ext_foreign_toplevel_handle_v1 *h) {
    (void)list;
    Thumbs *thumbs = data;
    Toplevel *t = g_new0(Toplevel, 1);
    t->thumbs = thumbs;
    t->handle = h;
    ext_foreign_toplevel_handle_v1_add_listener(h, &toplevel_listener, t);
    g_ptr_array_add(thumbs->toplevels, t);
}
static void list_finished(void *data, struct ext_foreign_toplevel_list_v1 *list) { (void)data; (void)list; }
static const struct ext_foreign_toplevel_list_v1_listener list_listener = {list_toplevel, list_finished};

/* ---- outputs ---- */

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                         const char *make, const char *model, int32_t transform) {
    (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)transform;
    Output *out = data;
    g_free(out->model);
    out->model = model && *model && g_ascii_strcasecmp(model, "Unknown") ? g_strdup(model) : NULL;
}
static void out_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)o; (void)refresh;
    Output *out = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        out->width = w;
        out->height = h;
    }
}
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t s) { (void)d; (void)o; (void)s; }
static void out_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    Output *out = data;
    g_free(out->name);
    out->name = g_strdup(name);
}
static void out_description(void *data, struct wl_output *o, const char *description) {
    (void)o;
    Output *out = data;
    g_free(out->description);
    out->description = g_strdup(description);
}
static const struct wl_output_listener output_listener = {
    out_geometry, out_mode, out_done, out_scale, out_name, out_description,
};

static void global_add(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    Thumbs *t = data;
    if (!strcmp(iface, wl_shm_interface.name)) {
        t->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, wl_output_interface.name) && version >= 4) {
        Output *out = g_new0(Output, 1);
        out->thumbs = t;
        out->global = name;
        out->output = wl_registry_bind(r, name, &wl_output_interface, 4);
        wl_output_add_listener(out->output, &output_listener, out);
        g_ptr_array_add(t->outputs, out);
    } else if (!strcmp(iface, ext_foreign_toplevel_list_v1_interface.name)) {
        t->list = wl_registry_bind(r, name, &ext_foreign_toplevel_list_v1_interface, 1);
        ext_foreign_toplevel_list_v1_add_listener(t->list, &list_listener, t);
    } else if (!strcmp(iface, ext_image_copy_capture_manager_v1_interface.name)) {
        t->copy = wl_registry_bind(r, name, &ext_image_copy_capture_manager_v1_interface, 1);
    } else if (!strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name)) {
        t->output_sources = wl_registry_bind(r, name, &ext_output_image_capture_source_manager_v1_interface, 1);
    } else if (!strcmp(iface, ext_foreign_toplevel_image_capture_source_manager_v1_interface.name)) {
        t->toplevel_sources = wl_registry_bind(r, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
    }
}
static void global_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = {global_add, global_remove};

static gboolean readable(gint fd, GIOCondition cond, gpointer data) {
    (void)fd;
    Thumbs *t = data;
    if ((cond & (G_IO_HUP | G_IO_ERR)) || wl_display_dispatch(t->display) < 0) {
        t->watch = 0;
        return G_SOURCE_REMOVE;
    }
    wl_display_flush(t->display);
    return G_SOURCE_CONTINUE;
}

Thumbs *thumbs_new(void) {
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return NULL;
    Thumbs *t = g_new0(Thumbs, 1);
    t->display = display;
    t->toplevels = g_ptr_array_new();
    t->outputs = g_ptr_array_new();
    t->registry = wl_display_get_registry(display);
    wl_registry_add_listener(t->registry, &registry_listener, t);
    wl_display_roundtrip(display); /* globals */
    wl_display_roundtrip(display); /* windows, outputs and their names */
    wl_display_roundtrip(display);
    t->watch = g_unix_fd_add(wl_display_get_fd(display), G_IO_IN | G_IO_HUP | G_IO_ERR, readable, t);
    return t;
}

static Toplevel *find_toplevel(Thumbs *t, const char *identifier) {
    for (guint i = 0; t && i < t->toplevels->len; ++i) {
        Toplevel *tl = t->toplevels->pdata[i];
        if (tl->identifier && !g_strcmp0(tl->identifier, identifier)) return tl;
    }
    return NULL;
}

static Output *find_output(Thumbs *t, const char *name) {
    for (guint i = 0; t && i < t->outputs->len; ++i) {
        Output *o = t->outputs->pdata[i];
        if (!g_strcmp0(o->name, name)) return o;
    }
    return NULL;
}

gboolean thumbs_toplevel_info(Thumbs *t, const char *identifier, const char **app_id, const char **title) {
    Toplevel *tl = find_toplevel(t, identifier);
    if (!tl) return FALSE;
    if (app_id) *app_id = tl->app_id;
    if (title) *title = tl->title;
    return TRUE;
}

gboolean thumbs_output_info(Thumbs *t, const char *name, const char **model, const char **description, int *width,
                            int *height) {
    Output *o = find_output(t, name);
    if (!o) return FALSE;
    if (model) *model = o->model;
    if (description) *description = o->description;
    if (width) *width = o->width;
    if (height) *height = o->height;
    return TRUE;
}

/* ---- one-frame captures ---- */

static void capture_free(Capture *c) {
    if (c->timeout) g_source_remove(c->timeout);
    if (c->frame) ext_image_copy_capture_frame_v1_destroy(c->frame);
    if (c->session) ext_image_copy_capture_session_v1_destroy(c->session);
    if (c->source) ext_image_capture_source_v1_destroy(c->source);
    if (c->buffer) wl_buffer_destroy(c->buffer);
    if (c->pixels) munmap(c->pixels, c->size);
    c->thumbs->captures = g_list_remove(c->thumbs->captures, c);
    g_free(c);
}

/* Converts the shared-memory frame to a cairo image no bigger than max_w x max_h. */
static cairo_surface_t *frame_image(Capture *c) {
    cairo_surface_t *full = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, c->width, c->height);
    if (cairo_surface_status(full) != CAIRO_STATUS_SUCCESS) return NULL;
    cairo_surface_flush(full);
    uint8_t *dst = cairo_image_surface_get_data(full);
    int dst_stride = cairo_image_surface_get_stride(full);
    for (int y = 0; y < c->height; ++y) {
        const uint8_t *s = (const uint8_t *)c->pixels + (size_t)y * c->stride;
        uint32_t *d = (uint32_t *)(dst + (size_t)y * dst_stride);
        for (int x = 0; x < c->width; ++x) {
            uint8_t r, g, b, a = 0xff;
            switch (c->format) {
            case WL_SHM_FORMAT_ARGB8888: b = s[0]; g = s[1]; r = s[2]; a = s[3]; s += 4; break;
            case WL_SHM_FORMAT_XRGB8888: b = s[0]; g = s[1]; r = s[2]; s += 4; break;
            case WL_SHM_FORMAT_ABGR8888: r = s[0]; g = s[1]; b = s[2]; a = s[3]; s += 4; break;
            case WL_SHM_FORMAT_XBGR8888: r = s[0]; g = s[1]; b = s[2]; s += 4; break;
            case WL_SHM_FORMAT_BGR888: r = s[0]; g = s[1]; b = s[2]; s += 3; break;
            default: /* WL_SHM_FORMAT_RGB888 */ b = s[0]; g = s[1]; r = s[2]; s += 3; break;
            }
            d[x] = (uint32_t)a << 24 | (uint32_t)r << 16 | (uint32_t)g << 8 | b; /* premultiplied, as in Wayland */
        }
    }
    cairo_surface_mark_dirty(full);
    double scale = MIN((double)c->max_w / c->width, (double)c->max_h / c->height);
    if (scale >= 1) return full;
    int w = MAX(1, (int)(c->width * scale + 0.5)), h = MAX(1, (int)(c->height * scale + 0.5));
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(small);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, full, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(full);
    return small;
}

static void finish(Capture *c, gboolean ok) {
    if (c->finished) return;
    c->finished = TRUE;
    cairo_surface_t *img = ok ? frame_image(c) : NULL;
    c->done(img, c->data);
    if (img) cairo_surface_destroy(img);
    capture_free(c);
}

static void frame_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) { (void)d; (void)f; (void)t; }
static void frame_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void frame_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns) {
    (void)d; (void)f; (void)hi; (void)lo; (void)ns;
}
static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f) {
    (void)f;
    finish(data, TRUE);
}
static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
    (void)f;
    (void)reason;
    finish(data, FALSE);
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    frame_transform, frame_damage, frame_time, frame_ready, frame_failed,
};

static void session_size(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
    (void)s;
    Capture *c = data;
    c->width = (int)w;
    c->height = (int)h;
}
static void session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t format) {
    (void)s;
    Capture *c = data;
    if (c->n_formats < (int)G_N_ELEMENTS(c->formats)) c->formats[c->n_formats++] = format;
}
static void session_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) {
    (void)d; (void)s; (void)a;
}
static void session_dmabuf_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f, struct wl_array *m) {
    (void)d; (void)s; (void)f; (void)m;
}

static gboolean make_buffer(Capture *c) {
    static const uint32_t preferred[] = {WL_SHM_FORMAT_ARGB8888, WL_SHM_FORMAT_XRGB8888, WL_SHM_FORMAT_ABGR8888,
                                         WL_SHM_FORMAT_XBGR8888, WL_SHM_FORMAT_BGR888, WL_SHM_FORMAT_RGB888};
    c->format = UINT32_MAX;
    for (guint i = 0; i < G_N_ELEMENTS(preferred) && c->format == UINT32_MAX; ++i)
        for (int j = 0; j < c->n_formats; ++j)
            if (c->formats[j] == preferred[i]) c->format = preferred[i];
    if (c->format == UINT32_MAX || c->width <= 0 || c->height <= 0 || !c->thumbs->shm) return FALSE;
    int bpp = c->format == WL_SHM_FORMAT_BGR888 || c->format == WL_SHM_FORMAT_RGB888 ? 3 : 4;
    c->stride = (c->width * bpp + 3) & ~3;
    c->size = (size_t)c->stride * c->height;
    int fd = memfd_create("stillo-share-thumb", MFD_CLOEXEC);
    if (fd < 0) return FALSE;
    if (ftruncate(fd, (off_t)c->size) < 0) {
        close(fd);
        return FALSE;
    }
    c->pixels = mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (c->pixels == MAP_FAILED) {
        c->pixels = NULL;
        close(fd);
        return FALSE;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(c->thumbs->shm, fd, (int32_t)c->size);
    c->buffer = wl_shm_pool_create_buffer(pool, 0, c->width, c->height, c->stride, c->format);
    wl_shm_pool_destroy(pool);
    close(fd);
    return c->buffer != NULL;
}

static void session_done(void *data, struct ext_image_copy_capture_session_v1 *s) {
    Capture *c = data;
    if (c->frame || c->finished) return;
    if (!make_buffer(c)) {
        finish(c, FALSE);
        return;
    }
    c->frame = ext_image_copy_capture_session_v1_create_frame(s);
    ext_image_copy_capture_frame_v1_add_listener(c->frame, &frame_listener, c);
    ext_image_copy_capture_frame_v1_attach_buffer(c->frame, c->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(c->frame, 0, 0, c->width, c->height);
    ext_image_copy_capture_frame_v1_capture(c->frame);
    wl_display_flush(c->thumbs->display);
}
static void session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s) {
    (void)s;
    finish(data, FALSE);
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    session_size, session_shm_format, session_dmabuf_device, session_dmabuf_format, session_done, session_stopped,
};

static gboolean capture_timeout(gpointer data) {
    Capture *c = data;
    c->timeout = 0;
    finish(c, FALSE);
    return G_SOURCE_REMOVE;
}

static void start(Thumbs *t, struct ext_image_capture_source_v1 *source, int max_w, int max_h, ThumbDone done,
                  gpointer data) {
    Capture *c = g_new0(Capture, 1);
    c->thumbs = t;
    c->source = source;
    c->max_w = max_w;
    c->max_h = max_h;
    c->done = done;
    c->data = data;
    t->captures = g_list_prepend(t->captures, c);
    c->session = ext_image_copy_capture_manager_v1_create_session(t->copy, source, 0);
    ext_image_copy_capture_session_v1_add_listener(c->session, &session_listener, c);
    c->timeout = g_timeout_add(2500, capture_timeout, c);
    wl_display_flush(t->display);
}

gboolean thumbs_capture_toplevel(Thumbs *t, const char *identifier, int max_w, int max_h, ThumbDone done, gpointer data) {
    Toplevel *tl = find_toplevel(t, identifier);
    if (!tl || !t->copy || !t->toplevel_sources) return FALSE;
    start(t, ext_foreign_toplevel_image_capture_source_manager_v1_create_source(t->toplevel_sources, tl->handle),
          max_w, max_h, done, data);
    return TRUE;
}

gboolean thumbs_capture_output(Thumbs *t, const char *name, int max_w, int max_h, ThumbDone done, gpointer data) {
    Output *o = find_output(t, name);
    if (!o || !t->copy || !t->output_sources) return FALSE;
    start(t, ext_output_image_capture_source_manager_v1_create_source(t->output_sources, o->output),
          max_w, max_h, done, data);
    return TRUE;
}

/* Pending captures report nothing: their callbacks' data may already be gone. */
void thumbs_free(Thumbs *t) {
    if (!t) return;
    while (t->captures) {
        Capture *c = t->captures->data;
        c->finished = TRUE;
        capture_free(c);
    }
    if (t->watch) g_source_remove(t->watch);
    wl_display_disconnect(t->display);
}
