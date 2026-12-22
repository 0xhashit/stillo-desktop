/* Title bars for native xdg-decoration clients and X11 apps that bring no frame of their own: VLC, xterm, Qt5 apps and
 * the like. The Xorg session draws the same bars from its window manager (src/x11/decor.c); here the
 * compositor shows the bar as a scene buffer above the app's surface, inside the window's node.
 *
 * Apps that draw their own frame tell X so with the Motif "no decorations" hint (GTK client-side frames,
 * Electron and Chromium do), so the bar is drawn only when decorations are left at their default.
 * Fullscreen windows have no bar. A plain click on the bar leaves a snapped window in place; dragging
 * moves it, a double click maximizes or restores, and the buttons minimize, maximize and close.
 * Such a window also gets resize edges: a band just outside its frame, plus its outermost pixels. */
#include "motion.h"
#include "internal.h"
#include <glib.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/util/edges.h>
#include <wlr/xwayland.h>

struct Decor {
    struct Window *window;
    struct wlr_scene_buffer *bar;
    FgDecorButton hover, pressed;
    struct wl_listener set_title, set_decorations, set_window_type;
    struct wl_list link;
    /* What the bar shows now, to repaint only on a change. */
    int width;
    double scale;
    bool active, maximized, rounded, light;
    const FgPalette *colors;
    FgDecorButton painted_hover, painted_pressed;
    char *title;
};

static struct wl_list all = {&all, &all};
static struct Decor *hovered, *pending, *last_click;
static double press_x, press_y;
static uint32_t last_click_time;

/* wlroots delivers a request before the first surface commit. Wait until the
 * xdg_surface is initialized, then send the mode in its first configure.
 * The bar itself follows the client's acknowledged mode on surface commit. */
void fg_wl_decor_configure(struct Window *w) {
    if (!w->xdg_decor || !w->xdg->base->initialized) return;
    enum wlr_xdg_toplevel_decoration_v1_mode mode = w->xdg_decor->requested_mode;
    if (mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE)
        mode = WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    wlr_xdg_toplevel_decoration_v1_set_mode(w->xdg_decor, mode);
}

static void requested_mode(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, decor_mode);
    fg_wl_decor_configure(w);
}

void fg_wl_decor_forget(struct Window *w) {
    if (!w->xdg_decor) return;
    wl_list_remove(&w->decor_mode.link);
    wl_list_remove(&w->decor_destroy.link);
    w->xdg_decor = NULL;
}

static void decoration_gone(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, decor_destroy);
    fg_wl_decor_forget(w);
    fg_wl_decor_refresh(w);
}

void fg_wl_new_decoration(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, new_decoration);
    struct wlr_xdg_toplevel_decoration_v1 *decoration = data;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w->xdg != decoration->toplevel) continue;
        w->xdg_decor = decoration;
        watch(&decoration->events.request_mode, &w->decor_mode, requested_mode);
        watch(&decoration->events.destroy, &w->decor_destroy, decoration_gone);
        if (w->mapped) fg_wl_decor_attach(w);
        fg_wl_decor_configure(w);
        return;
    }
}

static bool wanted(struct Window *w) {
    if (w->xdg)
        return w->xdg_decor && !w->xdg->scheduled.fullscreen &&
               w->xdg_decor->current.mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    struct wlr_xwayland_surface *x = w->x11;
    if (!x || x->override_redirect || x->fullscreen || x->decorations != WLR_XWAYLAND_SURFACE_DECORATIONS_ALL)
        return false;
    if (x->window_type_len == 0) return true;
    return wlr_xwayland_surface_has_window_type(x, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL) ||
           wlr_xwayland_surface_has_window_type(x, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG) ||
           wlr_xwayland_surface_has_window_type(x, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY);
}

static double output_scale(struct Desktop *d) {
    double scale = 1;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) if (m->output && m->output->scale > scale) scale = m->output->scale;
    return scale;
}

static void drop_bar(struct Decor *c) {
    if (c->bar) wlr_scene_node_destroy(&c->bar->node);
    c->bar = NULL;
    c->width = 0;
    if (hovered == c) hovered = NULL;
    if (pending == c) pending = NULL;
    if (last_click == c) last_click = NULL;
}

static void paint(struct Decor *c) {
    struct Window *w = c->window;
    if (!c->bar) return;
    int width = MAX(1, fg_wl_geometry(w).width);
    double scale = output_scale(w->desktop);
    bool active = w->desktop->focused == w;
    bool maximized = w->fixed && w->zone == FG_ZONE_MAXIMIZE;
    bool rounded = !w->fixed && !w->pip;
    const char *title = w->xdg ? w->xdg->title : w->x11->title;
    if (!title) title = "";
    bool light;
    const FgPalette *colors = fg_wl_colors(&light);
    if (c->light == light && c->colors == colors && c->width == width && c->scale == scale && c->active == active && c->maximized == maximized &&
        c->rounded == rounded && c->painted_hover == c->hover && c->painted_pressed == c->pressed && c->title &&
        strcmp(c->title, title) == 0)
        return;
    fg_wl_titlebar_paint(c->bar, width, scale, title, active, maximized, rounded, c->hover, c->pressed);
    c->width = width;
    c->light = light;
    c->colors = colors;
    c->scale = scale;
    c->active = active;
    c->maximized = maximized;
    c->rounded = rounded;
    c->painted_hover = c->hover;
    c->painted_pressed = c->pressed;
    g_free(c->title);
    c->title = g_strdup(title);
}

/* Repaints the bars when the color theme or the light and dark appearance changed; cheap otherwise. */
void fg_wl_decor_recolor(void) {
    static const FgPalette *painted;
    static bool painted_light;
    if (wl_list_empty(&all)) return;
    bool light;
    const FgPalette *colors = fg_wl_colors(&light);
    if (colors == painted && light == painted_light) return;
    painted = colors;
    painted_light = light;
    struct Decor *c;
    wl_list_for_each(c, &all, link) paint(c);
}

void fg_wl_decor_refresh(struct Window *w) {
    struct Decor *c = w ? w->decor : NULL;
    if (!c) return;
    int want = w->mapped && wanted(w) ? FG_DECOR_HEIGHT : 0;
    if (want != w->bar) {
        /* Keep the app where it is on screen: the frame grows or shrinks above it. */
        wlr_scene_node_set_position(&w->tree->node, w->tree->node.x, w->tree->node.y - (want - w->bar));
        w->bar = want;
        if (w->content) wlr_scene_node_set_position(&w->content->node, 0, want);
        if (!want) drop_bar(c);
        fg_wl_corners_refresh(w);
        fg_wl_borders_refresh(w);
    }
    if (!want) return;
    if (!c->bar) {
        c->bar = wlr_scene_buffer_create(w->tree, NULL);
        if (!c->bar) return;
        c->bar->node.data = c;
        c->width = 0;
    }
    wlr_scene_node_set_position(&c->bar->node, 0, 0);
    paint(c);
}

static void title_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Decor *c = wl_container_of(listener, c, set_title);
    paint(c);
}

static void decorations_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Decor *c = wl_container_of(listener, c, set_decorations);
    fg_wl_decor_refresh(c->window);
}

static void type_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Decor *c = wl_container_of(listener, c, set_window_type);
    fg_wl_decor_refresh(c->window);
}

void fg_wl_decor_attach(struct Window *w) {
    if ((w->x11 && w->x11->override_redirect) || w->decor) return;
    struct Decor *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->window = w;
    w->decor = c;
    if (w->xdg) {
        watch(&w->xdg->events.set_title, &c->set_title, title_changed);
    } else {
        watch(&w->x11->events.set_title, &c->set_title, title_changed);
        watch(&w->x11->events.set_decorations, &c->set_decorations, decorations_changed);
        watch(&w->x11->events.set_window_type, &c->set_window_type, type_changed);
    }
    wl_list_insert(&all, &c->link);
    fg_wl_decor_refresh(w);
}

void fg_wl_decor_detach(struct Window *w) {
    struct Decor *c = w ? w->decor : NULL;
    if (!c) return;
    drop_bar(c);
    wl_list_remove(&c->set_title.link);
    if (w->x11) {
        wl_list_remove(&c->set_decorations.link);
        wl_list_remove(&c->set_window_type.link);
    } else if (w->content && w->bar) {
        wlr_scene_node_set_position(&w->content->node, 0, 0);
    }
    wl_list_remove(&c->link);
    g_free(c->title);
    free(c);
    w->decor = NULL;
    w->bar = 0;
    w->content = NULL;
}

/* The bar under the pointer, with the pointer's position on it. */
static struct Decor *under_pointer(struct Desktop *d, double *bx, double *by) {
    if (d->locked || d->overview) return NULL;
    struct wlr_scene_node *node = wlr_scene_node_at(&d->scene->tree.node, d->cursor->x, d->cursor->y, bx, by);
    if (!node || node->type != WLR_SCENE_NODE_BUFFER || !node->data) return NULL;
    struct Decor *c;
    wl_list_for_each(c, &all, link) if (c->bar && &c->bar->node == node) return c;
    return NULL;
}

static FgDecorButton button_at(struct Decor *c, double x, double y) {
    int width = c->width;
    for (FgDecorButton b = FG_DECOR_MINIMIZE; b <= FG_DECOR_CLOSE; b++) {
        FgRect r = fg_wl_titlebar_button(width, b);
        if (x >= r.x - FG_DECOR_GAP / 2 && x < r.x + r.width + FG_DECOR_GAP / 2 && y >= 0 && y < FG_DECOR_HEIGHT)
            return b;
    }
    return FG_DECOR_NONE;
}

static void set_hover(struct Decor *c, FgDecorButton which) {
    if (hovered && hovered != c) {
        hovered->hover = FG_DECOR_NONE;
        paint(hovered);
    }
    hovered = c;
    if (c && c->hover != which) {
        c->hover = which;
        paint(c);
    }
}

enum { EDGE_OUTSIDE = 8, EDGE_INSIDE = 3, EDGE_CORNER = 18 };

/* The decorated window whose resize edge is under the pointer, and which edges. Windows are tried from the
 * top down; a window that covers the pointer hides the edges of those below it. */
static struct Window *edge_under_pointer(struct Desktop *d, uint32_t *edges) {
    if (d->locked || d->overview || d->drag) return NULL;
    double x = d->cursor->x, y = d->cursor->y;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        int lx, ly;
        if (!fg_wl_shown(w) || !wlr_scene_node_coords(&w->tree->node, &lx, &ly)) continue;
        FgRect r = fg_wl_geometry(w);
        bool inside = x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
        bool near = x >= r.x - EDGE_OUTSIDE && x < r.x + r.width + EDGE_OUTSIDE &&
                    y >= r.y - EDGE_OUTSIDE && y < r.y + r.height + EDGE_OUTSIDE;
        if (!near) continue;
        bool resizable = w->decor && w->decor->bar && !w->fixed && r.width > 0 && r.height > 0;
        if (resizable) {
            uint32_t e = 0;
            double left = x - r.x, right = r.x + r.width - x, top = y - r.y, bottom = r.y + r.height - y;
            if (left < EDGE_INSIDE) e |= WLR_EDGE_LEFT;
            else if (right <= EDGE_INSIDE) e |= WLR_EDGE_RIGHT;
            if (top < EDGE_INSIDE) e |= WLR_EDGE_TOP;
            else if (bottom <= EDGE_INSIDE) e |= WLR_EDGE_BOTTOM;
            /* Near a corner, the band along either side picks up the other edge too. */
            if ((e & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) && top < EDGE_CORNER) e |= WLR_EDGE_TOP;
            else if ((e & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) && bottom < EDGE_CORNER) e |= WLR_EDGE_BOTTOM;
            if ((e & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) && left < EDGE_CORNER) e |= WLR_EDGE_LEFT;
            else if ((e & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) && right < EDGE_CORNER) e |= WLR_EDGE_RIGHT;
            if (e) {
                *edges = e;
                return w;
            }
        }
        if (inside) return NULL;
    }
    return NULL;
}

static const char *edge_cursor(uint32_t e) {
    bool l = e & WLR_EDGE_LEFT, r = e & WLR_EDGE_RIGHT, t = e & WLR_EDGE_TOP, b = e & WLR_EDGE_BOTTOM;
    if (t && l) return "nw-resize";
    if (t && r) return "ne-resize";
    if (b && l) return "sw-resize";
    if (b && r) return "se-resize";
    if (t) return "n-resize";
    if (b) return "s-resize";
    return l ? "w-resize" : "e-resize";
}

bool fg_wl_decor_motion(struct Desktop *d) {
    if (pending) {
        if (fabs(d->cursor->x - press_x) + fabs(d->cursor->y - press_y) < 5) return true;
        /* Only a real drag picks the window up, so a click does not unsnap it. */
        struct Window *w = pending->window;
        pending = NULL;
        set_hover(NULL, FG_DECOR_NONE);
        fg_wl_begin_drag(w, 0);
        d->swallowed_button = BTN_LEFT;
        return true;
    }
    double bx, by;
    struct Decor *held = NULL;
    wl_list_for_each(held, &all, link) if (held->pressed != FG_DECOR_NONE) break;
    uint32_t edges;
    /* A button held in an app keeps its drag there (text selection, sliders) when it crosses an edge. */
    if (&held->link == &all && !d->seat->pointer_state.button_count && edge_under_pointer(d, &edges)) {
        set_hover(NULL, FG_DECOR_NONE);
        wlr_seat_pointer_notify_clear_focus(d->seat);
        wlr_cursor_set_xcursor(d->cursor, d->xcursors, edge_cursor(edges));
        return true;
    }
    struct Decor *c = under_pointer(d, &bx, &by);
    if (&held->link == &all) held = NULL;
    if (held) {
        /* A pressed button stays lit only while the pointer is still over it. */
        FgDecorButton over = c == held ? button_at(c, bx, by) : FG_DECOR_NONE;
        set_hover(held, over == held->pressed ? over : FG_DECOR_NONE);
        return true;
    }
    if (!c) {
        set_hover(NULL, FG_DECOR_NONE);
        return false;
    }
    set_hover(c, button_at(c, bx, by));
    wlr_seat_pointer_notify_clear_focus(d->seat);
    wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
    return true;
}

static void toggle_maximize(struct Window *w) {
    struct Desktop *d = w->desktop;
    if (w->fixed && w->zone == FG_ZONE_MAXIMIZE) fg_wl_restore(w);
    else fg_wl_snap(w, FG_ZONE_MAXIMIZE, d->cursor->x, d->cursor->y);
}

bool fg_wl_decor_press(struct Desktop *d, uint32_t time) {
    uint32_t edges;
    struct Window *edge = edge_under_pointer(d, &edges);
    if (edge) {
        fg_wl_focus(d, edge);
        fg_wl_begin_drag(edge, edges);
        return true;
    }
    double bx, by;
    struct Decor *c = under_pointer(d, &bx, &by);
    if (!c) return false;
    struct Window *w = c->window;
    fg_wl_focus(d, w);
    FgDecorButton b = button_at(c, bx, by);
    if (b != FG_DECOR_NONE) {
        c->pressed = b;
        paint(c);
        return true;
    }
    if (last_click == c && time - last_click_time < 400) {
        last_click = NULL;
        toggle_maximize(w);
        return true;
    }
    last_click = c;
    last_click_time = time;
    pending = c;
    press_x = d->cursor->x;
    press_y = d->cursor->y;
    return true;
}

bool fg_wl_decor_release(struct Desktop *d) {
    pending = NULL;
    struct Decor *c;
    wl_list_for_each(c, &all, link) {
        if (c->pressed == FG_DECOR_NONE) continue;
        FgDecorButton which = c->pressed;
        c->pressed = FG_DECOR_NONE;
        double bx, by;
        bool over = under_pointer(d, &bx, &by) == c && button_at(c, bx, by) == which;
        paint(c);
        if (!over) return true;
        struct Window *w = c->window;
        if (which == FG_DECOR_MINIMIZE) fg_wl_minimize(w, true, true);
        else if (which == FG_DECOR_MAXIMIZE) toggle_maximize(w);
        else if (w->xdg) wlr_xdg_toplevel_send_close(w->xdg);
        else wlr_xwayland_surface_close(w->x11);
        return true;
    }
    return false;
}
