#ifndef STILLO_X11_MOTION_H
#define STILLO_X11_MOTION_H

#include "../core/stillo.h"
#include <cairo-xcb.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    xcb_connection_t *connection;
    xcb_screen_t *screen;
    xcb_visualtype_t *visual;
    bool composite, input_shape;
} FgX11Renderer;

typedef struct {
    xcb_pixmap_t pixmap;
    cairo_surface_t *image;
    int width, height;
} FgX11Snapshot;

typedef struct {
    xcb_window_t overlay;
    xcb_pixmap_t buffer;
    cairo_surface_t *surface;
    FgRect from, to;
    int64_t started;
    bool restoring;
} FgX11Motion;

void fg_x11_renderer_init(FgX11Renderer *renderer, xcb_connection_t *connection, xcb_screen_t *screen);
void fg_x11_take_snapshot(FgX11Renderer *renderer, FgX11Snapshot *snapshot, xcb_window_t source, FgRect rect);
void fg_x11_drop_snapshot(FgX11Renderer *renderer, FgX11Snapshot *snapshot);
bool fg_x11_begin_motion(FgX11Renderer *renderer, FgX11Motion *motion, const FgX11Snapshot *snapshot,
                         FgRect from, FgRect to, xcb_window_t sibling, bool restoring);
bool fg_x11_draw_motion(FgX11Renderer *renderer, FgX11Motion *motion, const FgX11Snapshot *snapshot, int64_t now);
void fg_x11_end_motion(FgX11Renderer *renderer, FgX11Motion *motion);
int64_t fg_x11_milliseconds(void);

#endif
