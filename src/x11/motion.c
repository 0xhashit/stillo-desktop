#define _POSIX_C_SOURCE 200809L
#include "motion.h"

#include <stdlib.h>
#include <time.h>
#include <xcb/composite.h>
#include <xcb/shape.h>

/* Keep a bounded, server-side thumbnail for each iconified window. */
enum { THUMB_WIDTH = 768, THUMB_HEIGHT = 512, DURATION_MS = 208 };

static bool succeeded(xcb_connection_t *connection, xcb_void_cookie_t cookie)
{
    xcb_generic_error_t *error = xcb_request_check(connection, cookie);
    bool ok = !error;
    free(error);
    return ok;
}

static xcb_visualtype_t *find_visual(xcb_screen_t *screen, xcb_visualid_t id)
{
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem; xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == id) return v.data;
    return NULL;
}

void fg_x11_renderer_init(FgX11Renderer *r, xcb_connection_t *connection, xcb_screen_t *screen)
{
    r->connection = connection;
    r->screen = screen;
    r->visual = find_visual(screen, screen->root_visual);
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(connection, &xcb_composite_id);
    if (ext && ext->present) {
        xcb_composite_query_version_reply_t *v = xcb_composite_query_version_reply(connection,
            xcb_composite_query_version(connection, 0, 4), NULL);
        r->composite = v && (v->major_version || v->minor_version >= 2);
        free(v);
    }
    ext = xcb_get_extension_data(connection, &xcb_shape_id);
    if (ext && ext->present) {
        xcb_shape_query_version_reply_t *v = xcb_shape_query_version_reply(connection,
            xcb_shape_query_version(connection), NULL);
        r->input_shape = v && (v->major_version > 1 || (v->major_version == 1 && v->minor_version >= 1));
        free(v);
    }
}

static void scale_image(cairo_surface_t *dest, cairo_surface_t *image, int sw, int sh, int w, int h)
{
    cairo_t *cr = cairo_create(dest);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_clip(cr);
    cairo_scale(cr, (double)w / sw, (double)h / sh);
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(dest);
}

void fg_x11_drop_snapshot(FgX11Renderer *r, FgX11Snapshot *snapshot)
{
    if (snapshot->image) cairo_surface_destroy(snapshot->image);
    if (snapshot->pixmap) xcb_free_pixmap(r->connection, snapshot->pixmap);
    *snapshot = (FgX11Snapshot){0};
}

void fg_x11_take_snapshot(FgX11Renderer *r, FgX11Snapshot *snapshot, xcb_window_t window, FgRect rect)
{
    xcb_connection_t *x = r->connection;
    fg_x11_drop_snapshot(r, snapshot);
    if (!r->composite || !r->visual || rect.width < 1 || rect.height < 1) return;
    xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(x, xcb_get_window_attributes(x, window), NULL);
    xcb_visualtype_t *visual = a && a->map_state == XCB_MAP_STATE_VIEWABLE ? find_visual(r->screen, a->visual) : NULL;
    free(a);
    if (!visual) return;

    xcb_pixmap_t source = xcb_generate_id(x);
    bool redirected = false;
    bool named = succeeded(x, xcb_composite_name_window_pixmap_checked(x, window, source));
    if (!named) {
        /* Plain X servers may have no compositor. Redirect just during capture. */
        redirected = succeeded(x, xcb_composite_redirect_window_checked(x, window, XCB_COMPOSITE_REDIRECT_AUTOMATIC));
        if (redirected) named = succeeded(x, xcb_composite_name_window_pixmap_checked(x, window, source));
    }
    if (named) {
        double scale = (double)THUMB_WIDTH / rect.width;
        if ((double)THUMB_HEIGHT / rect.height < scale) scale = (double)THUMB_HEIGHT / rect.height;
        if (scale > 1) scale = 1;
        int w = (int)(rect.width * scale + .5), h = (int)(rect.height * scale + .5);
        if (!w) w = 1;
        if (!h) h = 1;
        xcb_pixmap_t target = xcb_generate_id(x);
        if (succeeded(x, xcb_create_pixmap_checked(x, r->screen->root_depth, target, r->screen->root, w, h))) {
            cairo_surface_t *image = cairo_xcb_surface_create(x, source, visual, rect.width, rect.height);
            snapshot->image = cairo_xcb_surface_create(x, target, r->visual, w, h);
            snapshot->pixmap = target;
            snapshot->width = w;
            snapshot->height = h;
            scale_image(snapshot->image, image, rect.width, rect.height, w, h);
            if (cairo_surface_status(image) || cairo_surface_status(snapshot->image)) fg_x11_drop_snapshot(r, snapshot);
            cairo_surface_destroy(image);
        }
        xcb_free_pixmap(x, source);
    }
    if (redirected) xcb_composite_unredirect_window(x, window, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
}

int64_t fg_x11_milliseconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void fg_x11_end_motion(FgX11Renderer *r, FgX11Motion *m)
{
    if (m->overlay) xcb_destroy_window(r->connection, m->overlay);
    if (m->surface) cairo_surface_destroy(m->surface);
    if (m->buffer) xcb_free_pixmap(r->connection, m->buffer);
    *m = (FgX11Motion){0};
}

static int interpolate(int from, int to, double progress)
{
    return from + (int)((to - from) * progress);
}

bool fg_x11_draw_motion(FgX11Renderer *r, FgX11Motion *m, const FgX11Snapshot *snapshot, int64_t now)
{
    double t = (double)(now - m->started) / DURATION_MS;
    if (t >= 1) return false;
    /* Decelerate into the restored position; accelerate toward the dock. */
    double progress = m->restoring ? 1 - (1-t)*(1-t)*(1-t) : t*t*(2-t);
    FgRect a = m->from, b = m->to;
    int w = interpolate(a.width, b.width, progress), h = interpolate(a.height, b.height, progress);
    uint32_t values[] = {interpolate(a.x, b.x, progress), interpolate(a.y, b.y, progress), w, h};
    scale_image(m->surface, snapshot->image, snapshot->width, snapshot->height, w, h);
    xcb_configure_window(r->connection, m->overlay, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
        XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
    xcb_clear_area(r->connection, false, m->overlay, 0, 0, w, h);
    return true;
}

bool fg_x11_begin_motion(FgX11Renderer *r, FgX11Motion *m, const FgX11Snapshot *snapshot,
                         FgRect from, FgRect to, xcb_window_t sibling, bool restoring)
{
    xcb_connection_t *x = r->connection;
    if (!snapshot->image || !r->input_shape || !sibling) return false;
    int w = from.width > to.width ? from.width : to.width;
    int h = from.height > to.height ? from.height : to.height;
    /* Avoid allocating an unbounded canvas for unusually large virtual desktops. */
    if ((int64_t)w * h > 16777216) return false;
    xcb_pixmap_t buffer = xcb_generate_id(x);
    if (!succeeded(x, xcb_create_pixmap_checked(x, r->screen->root_depth, buffer, r->screen->root, w, h))) return false;
    m->buffer = buffer;
    m->surface = cairo_xcb_surface_create(x, buffer, r->visual, w, h);
    xcb_window_t overlay = xcb_generate_id(x);
    uint32_t attrs[] = {buffer, 1};
    if (cairo_surface_status(m->surface) || !succeeded(x, xcb_create_window_checked(x,
            XCB_COPY_FROM_PARENT, overlay, r->screen->root, from.x, from.y, from.width, from.height, 0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT, r->screen->root_visual, XCB_CW_BACK_PIXMAP | XCB_CW_OVERRIDE_REDIRECT, attrs))) {
        fg_x11_end_motion(r, m);
        return false;
    }
    m->overlay = overlay;
    uint32_t order[] = {sibling, XCB_STACK_MODE_ABOVE};
    /* No global raise or input grabs. A screen locker can cover this overlay. */
    if (!succeeded(x, xcb_shape_rectangles_checked(x, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT,
            XCB_CLIP_ORDERING_UNSORTED, overlay, 0, 0, 0, NULL)) ||
        !succeeded(x, xcb_configure_window_checked(x, overlay, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order))) {
        fg_x11_end_motion(r, m);
        return false;
    }
    m->from = from;
    m->to = to;
    m->restoring = restoring;
    m->started = fg_x11_milliseconds();
    fg_x11_draw_motion(r, m, snapshot, m->started);
    xcb_map_window(x, overlay);
    return true;
}
