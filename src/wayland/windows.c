#include "motion.h"
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include <xcb/xcb_icccm.h>
#include <glib.h>
#include <stdlib.h>

struct wlr_surface *fg_wl_surface(struct Window *w) {
    return w->xdg ? w->xdg->base->surface : w->x11->surface;
}

FgRect fg_wl_geometry(struct Window *w) {
    struct wlr_box box = {0};
    if (w->xdg) box = w->xdg->base->geometry;
    else { box.width = w->x11->width; box.height = w->x11->height; }
    return (FgRect){w->tree->node.x - w->slide_x, w->tree->node.y - w->slide_y, box.width, box.height + w->bar};
}

void fg_wl_place(struct Window *w, FgRect box) {
    if (box.width < 1) box.width = 1;
    if (box.height < 1) box.height = 1;
    fg_wl_decor_refresh(w);
    wlr_scene_node_set_position(&w->tree->node, box.x + w->slide_x, box.y + w->slide_y);
    /* Moving a window must not ask the app to redraw: only a new size is sent to it. A configure per pointer
     * motion had every app repaint its whole window while dragged, which lags on large or scaled screens. */
    if (w->xdg) {
        int height = MAX(1, box.height - w->bar);
        if (w->xdg->scheduled.width != box.width || w->xdg->scheduled.height != height)
            wlr_xdg_toplevel_set_size(w->xdg, box.width, height);
    } else {
        /* box is the frame; an X11 app with a title bar from us gets the part below the bar. */
        wlr_xwayland_surface_configure(w->x11, box.x, box.y + w->bar, box.width, MAX(1, box.height - w->bar));
        fg_wl_decor_refresh(w);
    }
}

static void remember(struct Window *w) {
    if (!w->fixed) w->restore = fg_wl_geometry(w);
    w->fixed = true;
}

static uint32_t tiled_edges(FgZone zone) {
    switch (zone) {
    case FG_ZONE_LEFT: case FG_ZONE_LEFT_THIRD: case FG_ZONE_LEFT_TWO_THIRDS:
        return WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
    case FG_ZONE_RIGHT: case FG_ZONE_RIGHT_THIRD: case FG_ZONE_RIGHT_TWO_THIRDS:
        return WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
    case FG_ZONE_CENTER_THIRD: return WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    case FG_ZONE_TOP: return WLR_EDGE_TOP | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    case FG_ZONE_BOTTOM: return WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    case FG_ZONE_TOP_LEFT: return WLR_EDGE_TOP | WLR_EDGE_LEFT;
    case FG_ZONE_TOP_RIGHT: return WLR_EDGE_TOP | WLR_EDGE_RIGHT;
    case FG_ZONE_BOTTOM_LEFT: return WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
    case FG_ZONE_BOTTOM_RIGHT: return WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
    default: return 0;
    }
}

void fg_wl_snap(struct Window *w, FgZone zone, double x, double y) {
    if (!w || !w->mapped || zone == FG_ZONE_NONE) return;
    if (w->pip) fg_wl_pip(w, false);
    remember(w);
    w->zone = zone;
    wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, false));
    if (w->xdg) {
        wlr_xdg_toplevel_set_fullscreen(w->xdg, false);
        wlr_xdg_toplevel_set_maximized(w->xdg, zone == FG_ZONE_MAXIMIZE);
        wlr_xdg_toplevel_set_tiled(w->xdg, tiled_edges(zone));
    } else {
        wlr_xwayland_surface_set_fullscreen(w->x11, false);
        wlr_xwayland_surface_set_maximized(w->x11, zone == FG_ZONE_MAXIMIZE, zone == FG_ZONE_MAXIMIZE);
    }
    fg_wl_place(w, fg_zone_rect(fg_wl_area(w->desktop, x, y, true), zone));
}

/* Moves a window to another output, keeping its place relative to the work area: a snapped or maximized
 * window takes the same zone there, a fullscreen one fills it, a free one keeps its relative position. */
void fg_wl_move_to_output(struct Window *w, struct wlr_output *output) {
    struct Desktop *d = w->desktop;
    if (!w->mapped || w->pip || !output)
        return;
    FgRect g = fg_wl_geometry(w);
    double cx = g.x + g.width / 2., cy = g.y + g.height / 2.;
    struct wlr_box box;
    wlr_output_layout_get_box(d->layout, output, &box);
    if (wlr_box_empty(&box) || wlr_output_layout_output_at(d->layout, cx, cy) == output)
        return;
    double tx = box.x + box.width / 2., ty = box.y + box.height / 2.;
    FgRect from = fg_wl_area(d, cx, cy, true), to = fg_wl_area(d, tx, ty, true);
    bool fullscreen = w->xdg ? w->xdg->current.fullscreen : w->x11->fullscreen;
    if (w->fixed)
        w->restore = fg_rect_carry(w->restore, from, to);
    if (fullscreen)
        fg_wl_place(w, (FgRect){box.x, box.y, box.width, box.height});
    else if (w->fixed && w->zone != FG_ZONE_NONE)
        fg_wl_snap(w, w->zone, tx, ty);
    else
        fg_wl_place(w, fg_rect_carry(g, from, to));
}

void fg_wl_restore(struct Window *w) {
    if (w && w->pip) { fg_wl_pip(w, false); return; }
    if (!w || !w->mapped || !w->fixed) return;
    w->fixed = false;
    w->zone = FG_ZONE_NONE;
    wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, false));
    if (w->xdg) {
        wlr_xdg_toplevel_set_tiled(w->xdg, 0);
        wlr_xdg_toplevel_set_maximized(w->xdg, false);
        wlr_xdg_toplevel_set_fullscreen(w->xdg, false);
    } else {
        wlr_xwayland_surface_set_maximized(w->x11, false, false);
        wlr_xwayland_surface_set_fullscreen(w->x11, false);
    }
    fg_wl_place(w, w->restore);
}

void fg_wl_enter(struct Desktop *d, struct wlr_surface *surface) {
    if (d->locked && !fg_wl_is_lock_surface(d, surface)) return;
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(d->seat);
    if (!surface) { wlr_seat_keyboard_notify_clear_focus(d->seat); return; }
    struct wlr_keyboard_modifiers empty = {0};
    if (d->locked)
        wlr_seat_keyboard_enter(d->seat, surface, kb ? kb->keycodes : NULL,
            kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : &empty);
    else
        wlr_seat_keyboard_notify_enter(d->seat, surface, kb ? kb->keycodes : NULL,
            kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : &empty);
}

void fg_wl_activate(struct Window *w, bool active) {
    if (w->xdg) wlr_xdg_toplevel_set_activated(w->xdg, active);
    else wlr_xwayland_surface_activate(w->x11, active);
    fg_wl_decor_refresh(w);
    fg_wl_toplevel_sync(w);
}

static void activate(struct Window *w, bool active) {
    fg_wl_activate(w, active);
}

void fg_wl_focus(struct Desktop *d, struct Window *w) {
    if (d->locked) return;
    if (w && (!w->mapped || (w->x11 && w->x11->override_redirect))) return;
    if (w && !fg_wl_on_workspace(w)) fg_wl_switch_workspace(d, w->workspace);
    if (w && w->minimized) fg_wl_minimize(w, false, true);
    if (w && w->aside) fg_wl_aside_return(w);
    struct Window *previous = d->focused;
    /* Set the new focus first: deactivating publishes the old window's state to the dock, which must
     * no longer see it as focused, or clicking its icon later minimizes it instead of raising it. */
    d->focused = w;
    if (previous && previous != w) activate(previous, false);
    if (w) {
        wl_list_remove(&w->link);
        wl_list_insert(&d->views, &w->link);
        wlr_scene_node_raise_to_top(&w->tree->node);
        fg_workspace_remember(&d->ws, w->workspace, w);
        if (w->x11) wlr_xwayland_surface_restack(w->x11, NULL, XCB_STACK_MODE_ABOVE);
        activate(w, true);
    }
    if (!d->keyboard_panel) fg_wl_enter(d, w ? fg_wl_surface(w) : NULL);
}

void fg_wl_refocus(struct Desktop *d) {
    struct Window *w = fg_workspace_recall(&d->ws, d->ws.current);
    if (w && fg_wl_shown(w) && fg_wl_on_workspace(w)) {
        fg_wl_focus(d, w);
        return;
    }
    wl_list_for_each(w, &d->views, link) {
        if (fg_wl_shown(w) && fg_wl_on_workspace(w) && !(w->x11 && w->x11->override_redirect)) {
            fg_wl_focus(d, w);
            return;
        }
    }
    fg_wl_focus(d, NULL);
}

void fg_wl_begin_drag(struct Window *w, uint32_t edges) {
    if (!w || !w->mapped || w->desktop->locked) return;
    struct Desktop *d = w->desktop;
    fg_wl_motion_cancel(w);
    FgRect box = fg_wl_geometry(w);
    if (w->fixed) {
        if (!edges && w->restore.width > 0) {
            double ratio = box.width ? (d->cursor->x - box.x) / box.width : 0.5;
            box = w->restore;
            box.x = (int)(d->cursor->x - ratio * box.width);
            box.y = (int)d->cursor->y - 12;
        }
        w->fixed = false;
        w->zone = FG_ZONE_NONE;
        wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, false));
        if (w->xdg) {
            wlr_xdg_toplevel_set_tiled(w->xdg, 0);
            wlr_xdg_toplevel_set_maximized(w->xdg, false);
            wlr_xdg_toplevel_set_fullscreen(w->xdg, false);
        } else {
            wlr_xwayland_surface_set_maximized(w->x11, false, false);
            wlr_xwayland_surface_set_fullscreen(w->x11, false);
        }
        fg_wl_place(w, box);
    }
    d->drag = w;
    d->drag_x = d->cursor->x;
    d->drag_y = d->cursor->y;
    d->drag_box = box;
    d->resize_edges = edges;
    if (edges && w->xdg) wlr_xdg_toplevel_set_resizing(w->xdg, true);
}

/* An app that maximizes before its first frame (Electron, from its saved window state) needs the size along with
 * the state: Element never draws when told "maximized" at 0x0. The size it wanted before is kept for restoring. */
static void size_unmapped(struct Window *w, bool fill, bool usable) {
    if (!fill) {
        if (!w->fixed) w->restore = (FgRect){0};
        wlr_xdg_toplevel_set_size(w->xdg, 0, 0);
        return;
    }
    FgRect area = fg_wl_area(w->desktop, w->desktop->cursor->x, w->desktop->cursor->y, usable);
    if (w->restore.width <= 0) {
        struct wlr_box own = w->xdg->base->pending.geometry; /* often sent just before, not committed yet */
        bool fits = own.width > 0 && own.height > 0 && own.width <= area.width && own.height <= area.height;
        w->restore = fits ? (FgRect){0, 0, own.width, own.height}
                          : (FgRect){0, 0, MAX(1, area.width * 2 / 3), MAX(1, area.height * 2 / 3)};
    }
    wlr_xdg_toplevel_set_size(w->xdg, MAX(1, area.width), MAX(1, area.height));
}

static void apply_state(struct Window *w) {
    /* wlroots 0.18+ may not configure an xdg surface before its initial commit; that commit
     * sends the first configure, and the request is honored when the window maps. */
    if (w->xdg && !w->xdg->base->initialized) return;
    bool fullscreen = w->xdg ? w->xdg->requested.fullscreen : w->x11->fullscreen;
    bool maximized = w->xdg ? w->xdg->requested.maximized :
        (w->x11->maximized_horz && w->x11->maximized_vert);
    if (w->xdg) {
        wlr_xdg_toplevel_set_maximized(w->xdg, maximized);
        wlr_xdg_toplevel_set_fullscreen(w->xdg, fullscreen);
    }
    if (!w->mapped) {
        if (w->xdg) size_unmapped(w, maximized || fullscreen, !fullscreen);
        return;
    }
    if (w->pip && (maximized || fullscreen)) fg_wl_pip(w, false);
    wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, fullscreen));
    fg_wl_toplevel_sync(w);
    if (maximized || fullscreen) {
        remember(w);
        w->zone = fullscreen ? FG_ZONE_NONE : FG_ZONE_MAXIMIZE;
        FgRect box = fg_wl_geometry(w);
        fg_wl_place(w, fg_wl_area(w->desktop, box.x + 1, box.y + 1, !fullscreen));
    } else if (w->fixed && (w->zone == FG_ZONE_MAXIMIZE || w->zone == FG_ZONE_NONE)) {
        /* Leaving maximized or fullscreen state; a snapped zone stays until the window is moved. */
        w->fixed = false;
        w->zone = FG_ZONE_NONE;
        fg_wl_place(w, w->restore);
    }
}

static void maximize(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, maximize);
    apply_state(w);
}

static void fullscreen(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, fullscreen);
    apply_state(w);
}

void fg_wl_minimize(struct Window *w, bool minimized, bool animate) {
    if (!w || !w->mapped || w->minimized == minimized || w->desktop->locked ||
        (w->x11 && w->x11->override_redirect)) return;
    struct Desktop *d = w->desktop;
    if (w->aside) { /* out of sight already */
        fg_wl_aside_forget(w);
        animate = false;
    }
    w->minimized = minimized;
    if (w->x11) wlr_xwayland_surface_set_minimized(w->x11, minimized);
    if (d->drag == w) d->drag = NULL;
    if (animate) fg_wl_motion_start(w, false);
    else {
        fg_wl_motion_cancel(w);
        wlr_scene_node_set_enabled(&w->tree->node, !minimized);
    }
    if (minimized && d->focused == w) fg_wl_refocus(d);
    fg_wl_toplevel_sync(w);
    struct wlr_surface *pointer = d->seat->pointer_state.focused_surface;
    if (minimized && pointer && wlr_surface_get_root_surface(pointer) == fg_wl_surface(w))
        wlr_seat_pointer_notify_clear_focus(d->seat);
}

static void minimize_request(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, minimize);
    bool minimized = !w->x11 || ((struct wlr_xwayland_minimize_event *)data)->minimize;
    fg_wl_minimize(w, minimized, true);
    if (!minimized) fg_wl_focus(w->desktop,w);
}

static void window_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, map);
    struct Desktop *d = w->desktop;
    fg_wl_overview_end(d, NULL);
    w->mapped = true;
    w->minimized = false;
    w->workspace = d->ws.current;
    struct Window *owner, *parent = NULL;
    wl_list_for_each(owner, &d->views, link) {
        bool parent_of = w->xdg ? owner->xdg && w->xdg->parent == owner->xdg :
                         owner->x11 && w->x11->parent == owner->x11;
        if (parent_of && owner != w && owner->mapped) { w->workspace = owner->workspace; parent = owner; break; }
    }
    const FgSavedWindow *saved = fg_wl_session_claim(w);
    if (!(w->x11 && w->x11->override_redirect))
        wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, false));
    if (w->xdg) {
        w->content = w->xdg->base->data;
        if (w->xdg_decor) fg_wl_decor_attach(w);
    } else {
        w->content = wlr_scene_subsurface_tree_create(w->tree, w->x11->surface);
        fg_wl_decor_attach(w);
        wlr_scene_node_set_position(&w->tree->node, w->x11->x, w->x11->y - w->bar);
    }
    if (!w->x11 || !w->x11->override_redirect) {
        FgRect area = fg_wl_area(d, d->cursor->x, d->cursor->y, true);
        FgRect box = fg_wl_geometry(w);
        /* Maximized or fullscreen before its first frame: place the size it returns to (size_unmapped). */
        bool filled = w->xdg && w->restore.width > 0 &&
                      (w->xdg->requested.maximized || w->xdg->requested.fullscreen);
        if (filled) {
            box.width = w->restore.width;
            box.height = w->restore.height + w->bar;
        }
        bool alert, keep = false;
        if (w->xdg) {
            struct wlr_xdg_toplevel_state *want = &w->xdg->current;
            alert = want->min_width > 0 && want->min_width == want->max_width &&
                    want->min_height > 0 && want->min_height == want->max_height;
        } else {
            /* X11 apps usually map at 0,0, under the top bar where their title bar cannot be reached; place them
             * like other windows unless the user asked for a position that lies on screen. */
            xcb_size_hints_t *h = w->x11->size_hints;
            alert = h && (h->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) && (h->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
                    h->min_width > 0 && h->min_width == h->max_width && h->min_height == h->max_height;
            box.x = w->x11->x;
            box.y = w->x11->y - w->bar;
            FgRect here = fg_wl_area(d, box.x + 1, box.y + 1, true);
            keep = h && (h->flags & XCB_ICCCM_SIZE_HINT_US_POSITION) && box.x >= here.x && box.y >= here.y &&
                   box.x + box.width <= here.x + here.width && box.y + box.height <= here.y + here.height;
        }
        /* A window larger than the work area (GTK's file chooser asks for ~1900x1500 on a
         * 1440x900 screen) is shrunk to fit, as far as its minimum size allows. */
        if (w->xdg && !filled && (box.width > area.width || box.height > area.height)) {
            struct wlr_xdg_toplevel_state *want = &w->xdg->current;
            int fit_w = MIN(box.width, MAX(area.width, want->min_width));
            int fit_h = MIN(box.height, MAX(area.height, want->min_height + w->bar));
            wlr_xdg_toplevel_set_size(w->xdg, fit_w, MAX(1, fit_h - w->bar));
            box.width = fit_w;
            box.height = fit_h;
        }
        int x, y;
        if (keep) {
            x = box.x;
            y = box.y;
        } else if (parent || alert) {
            /* Dialogs, and fixed-size alerts such as confirmations, open centered over their window or screen. */
            FgRect over = parent ? fg_wl_geometry(parent) : area;
            x = over.x + (over.width - box.width) / 2;
            y = over.y + (over.height - box.height) / 2;
            if (x + box.width > area.x + area.width) x = area.x + area.width - box.width;
            if (y + box.height > area.y + area.height) y = area.y + area.height - box.height;
            if (x < area.x) x = area.x;
            if (y < area.y) y = area.y;
        } else {
            int delta = 16 + 24 * (d->placements++ % 6);
            x = area.x + (box.width + delta <= area.width ? delta : 0);
            y = area.y + (box.height + delta <= area.height ? delta : 0);
        }
        wlr_scene_node_set_position(&w->tree->node, x, y);
        if (filled) {
            w->restore = (FgRect){x, y, box.width, box.height};
            w->fixed = true;
        }
        if (w->x11 && (x != w->x11->x || y + w->bar != w->x11->y))
            wlr_xwayland_surface_configure(w->x11, x, y + w->bar, box.width, MAX(1, box.height - w->bar));
    }
    wlr_scene_node_set_enabled(&w->tree->node, true);
    apply_state(w);
    if (saved) fg_wl_session_place(w, saved);
    fg_wl_toplevel_map(w);
    fg_wl_corners_attach(w);
    fg_wl_borders_attach(w);
    fg_wl_pip_mapped(w);
    /* A restored window waiting on another workspace must not pull the desktop over to it. */
    if (!saved || (!saved->minimized && fg_wl_on_workspace(w))) fg_wl_focus(d, w);
    if (!(w->x11 && w->x11->override_redirect)) fg_wl_motion_start(w,true);
}

static void window_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, unmap);
    struct Desktop *d = w->desktop;
    w->mapped = false;
    w->pip = false;
    fg_wl_decor_detach(w);
    fg_wl_corners_detach(w);
    fg_wl_borders_detach(w);
    fg_wl_session_forget(w);
    fg_wl_toplevel_unmap(w);
    fg_wl_aside_forget(w);
    fg_wl_motion_cancel(w);
    if (w == d->drag) d->drag = NULL;
    fg_workspace_forget(&d->ws, w);
    if (w == d->focused) { d->focused = NULL; fg_wl_refocus(d); }
    wlr_scene_node_set_enabled(&w->tree->node, false);
    fg_wl_overview_forget(d, w);
    fg_wl_switcher_forget(d, w);
    if (w->x11) {
        struct wlr_scene_node *node, *next;
        wl_list_for_each_safe(node, next, &w->tree->children, link) wlr_scene_node_destroy(node);
    }
}

static void window_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, destroy);
    fg_workspace_forget(&w->desktop->ws, w);
    fg_wl_decor_forget(w);
    fg_wl_decor_detach(w);
    fg_wl_corners_detach(w);
    fg_wl_borders_detach(w);
    fg_wl_pip_forget(w);
    wl_list_remove(&w->link);
    wl_list_remove(&w->destroy.link);
    fg_wl_toplevel_unmap(w);
    fg_wl_aside_forget(w);
    fg_wl_motion_cancel(w);
    wl_list_remove(&w->minimize.link);
    wl_list_remove(&w->maximize.link);
    wl_list_remove(&w->fullscreen.link);
    wl_list_remove(&w->move.link);
    wl_list_remove(&w->resize.link);
    if (w->xdg) {
        wl_list_remove(&w->map.link);
        wl_list_remove(&w->unmap.link);
        wl_list_remove(&w->commit.link);
    } else {
        wl_list_remove(&w->configure.link);
        wl_list_remove(&w->geometry.link);
        wl_list_remove(&w->associate.link);
        wl_list_remove(&w->dissociate.link);
        wl_list_remove(&w->x_activate.link);
    }
    wlr_scene_node_destroy(&w->tree->node);
    free(w);
}

static struct Window *create_window(struct Desktop *d) {
    struct Window *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->desktop = d;
    w->tree = wlr_scene_tree_create(d->windows);
    if (!w->tree) { free(w); return NULL; }
    wlr_scene_node_set_enabled(&w->tree->node, false);
    wl_list_insert(&d->views, &w->link);
    return w;
}

static void request_move(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, move);
    struct wlr_xdg_toplevel_move_event *e = data;
    if (wlr_seat_validate_pointer_grab_serial(w->desktop->seat, fg_wl_surface(w), e->serial))
        fg_wl_begin_drag(w, 0);
}

static void request_resize(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, resize);
    struct wlr_xdg_toplevel_resize_event *e = data;
    if (wlr_seat_validate_pointer_grab_serial(w->desktop->seat, fg_wl_surface(w), e->serial))
        fg_wl_begin_drag(w, e->edges);
}

/* A menu of an app window lives in d->popups, above the bar and dock, in a holder that follows the window.
 * A wallpaper or bottom-layer menu gets such a holder too. Nested menus go inside their parent menu's tree.
 * Every menu is kept on the output it opens on. */
struct Popup {
    struct Desktop *desktop;
    struct wlr_xdg_popup *popup;
    struct wlr_scene_tree *holder, *parent_tree;  // holder and parent_tree are set for a window's own menus
    bool placed;
    struct wl_listener commit, reposition, destroy;
};

static void popup_follow(struct Popup *p) {
    int x = 0, y = 0;
    bool shown = wlr_scene_node_coords(&p->parent_tree->node, &x, &y);
    wlr_scene_node_set_position(&p->holder->node, x, y);
    wlr_scene_node_set_enabled(&p->holder->node, shown);
}

static void popup_unconstrain(struct Popup *p) {
    /* Keep the menu on the output it opens on (under the pointer), in the root window surface's coordinates. */
    struct wlr_xdg_surface *root = p->popup->base;
    struct wlr_layer_surface_v1 *layer = NULL;
    while (root->role == WLR_XDG_SURFACE_ROLE_POPUP && root->popup && root->popup->parent) {
        struct wlr_xdg_surface *up = wlr_xdg_surface_try_from_wlr_surface(root->popup->parent);
        if (!up) {
            /* The shell places its bar and dock menus itself, so they and the bar's tooltips are only kept
             * from running off their own display. A wallpaper menu opens at the pointer, anywhere. */
            layer = wlr_layer_surface_v1_try_from_wlr_surface(root->popup->parent);
            if (!layer) return;
            if (layer->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
                struct wlr_scene_tree *tree = layer->data;
                struct wlr_box whole;
                if (!tree || !layer->output) return;
                wlr_output_layout_get_box(p->desktop->layout, layer->output, &whole);
                if (wlr_box_empty(&whole)) return;
                int lx = 0, ly = 0;
                wlr_scene_node_coords(&tree->node, &lx, &ly);
                whole.x -= lx;
                whole.y -= ly;
                wlr_xdg_popup_unconstrain_from_box(p->popup, &whole);
                return;
            }
            break;
        }
        root = up;
    }
    struct wlr_scene_tree *root_tree = layer ? layer->data : root->data;
    if (!root_tree) return;
    int rx = 0, ry = 0;
    wlr_scene_node_coords(&root_tree->node, &rx, &ry);
    if (!layer) {
        rx -= root->current.geometry.x;
        ry -= root->current.geometry.y;
    }
    struct wlr_cursor *cursor = p->desktop->cursor;
    FgRect area = fg_wl_area(p->desktop, cursor->x, cursor->y, false);
    struct wlr_box box = {area.x - rx, area.y - ry, area.width, area.height};
    wlr_xdg_popup_unconstrain_from_box(p->popup, &box);
}

/* wlroots 0.18+ announces a popup when it is created. A layer-shell menu (the bar's or the dock's)
 * gets its parent only afterwards, through get_popup, so the menu is placed on its initial commit. */
static void popup_place(struct Popup *p) {
    struct Desktop *d = p->desktop;
    struct wlr_xdg_surface *s = p->popup->base;
    struct wlr_surface *parent = p->popup->parent;
    struct wlr_xdg_surface *xdg = parent ? wlr_xdg_surface_try_from_wlr_surface(parent) : NULL;
    struct wlr_layer_surface_v1 *layer = parent ? wlr_layer_surface_v1_try_from_wlr_surface(parent) : NULL;
    struct wlr_scene_tree *tree = xdg ? xdg->data : layer ? layer->data : NULL;
    p->placed = true;
    if (tree) {
        /* The wallpaper's menu would otherwise open behind the windows, inside the background layer. */
        bool below_windows = layer && layer->current.layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP;
        if ((xdg && xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) || below_windows) {
            p->parent_tree = tree;
            p->holder = wlr_scene_tree_create(d->popups);
            if (p->holder) {
                popup_follow(p);
                tree = p->holder;
            }
        }
        s->data = wlr_scene_xdg_surface_create(tree, s);
        popup_unconstrain(p);
    }
    /* Every popup needs its first configure, even one this compositor will not show. */
    wlr_xdg_surface_schedule_configure(s);
}

static void popup_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, commit);
    if (p->popup->base->initial_commit && !p->placed) popup_place(p);
    if (p->holder) popup_follow(p);
}

static void popup_reposition(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, reposition);
    if (p->placed) popup_unconstrain(p);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, destroy);
    wl_list_remove(&p->commit.link);
    wl_list_remove(&p->reposition.link);
    wl_list_remove(&p->destroy.link);
    if (p->holder) wlr_scene_node_destroy(&p->holder->node);
    free(p);
}

void fg_wl_new_xdg_popup(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, xdg_popup);
    struct wlr_xdg_popup *popup = data;
    struct Popup *p = calloc(1, sizeof(*p));
    if (!p) { wl_client_post_no_memory(wl_resource_get_client(popup->resource)); return; }
    p->desktop = d;
    p->popup = popup;
    watch(&popup->base->surface->events.commit, &p->commit, popup_commit);
    watch(&popup->events.reposition, &p->reposition, popup_reposition);
    watch(&popup->events.destroy, &p->destroy, popup_destroy);
}

static void xdg_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, commit);
    /* wlroots 0.18+ leaves the first configure to the compositor. A zero size lets the client choose. */
    if (w->xdg->base->initial_commit) {
        fg_wl_decor_configure(w);
        wlr_xdg_toplevel_set_size(w->xdg, 0, 0);
    } else {
        fg_wl_decor_refresh(w);
        fg_wl_pip_commit(w);
    }
}

void fg_wl_new_xdg_toplevel(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, xdg_toplevel);
    struct wlr_xdg_toplevel *toplevel = data;
    struct wlr_xdg_surface *s = toplevel->base;
    struct Window *w = create_window(d);
    if (!w) { wl_client_post_no_memory(wl_resource_get_client(toplevel->resource)); return; }
    w->xdg = toplevel;
    s->data = wlr_scene_xdg_surface_create(w->tree, s);
    watch(&s->surface->events.commit, &w->commit, xdg_commit);
    watch(&s->surface->events.map, &w->map, window_map);
    watch(&s->surface->events.unmap, &w->unmap, window_unmap);
    /* The toplevel role can end before its xdg_surface; the window ends with the role. */
    watch(&toplevel->events.destroy, &w->destroy, window_destroy);
    watch(&toplevel->events.request_move, &w->move, request_move);
    watch(&toplevel->events.request_resize, &w->resize, request_resize);
    watch(&toplevel->events.request_minimize, &w->minimize, minimize_request);
    watch(&toplevel->events.request_maximize, &w->maximize, maximize);
    watch(&toplevel->events.request_fullscreen, &w->fullscreen, fullscreen);
    fg_wl_pip_watch(w);
}

static void x_associate(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, associate);
    watch(&w->x11->surface->events.map, &w->map, window_map);
    watch(&w->x11->surface->events.unmap, &w->unmap, window_unmap);
}

static void x_dissociate(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, dissociate);
    wl_list_remove(&w->map.link);
    wl_list_remove(&w->unmap.link);
}

static void x_configure(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, configure);
    struct wlr_xwayland_surface_configure_event *e = data;
    /* The app asks for its own rect; the frame adds our title bar above it. */
    fg_wl_place(w, fg_wl_pip_adjust(w, (FgRect){e->x, e->y - w->bar, e->width, e->height + w->bar}));
}

static void x_geometry(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, geometry);
    wlr_scene_node_set_position(&w->tree->node, w->x11->x + w->slide_x, w->x11->y - w->bar + w->slide_y);
    fg_wl_decor_refresh(w);
}

/* X11 apps that draw their own frame (Spotify, Chromium, Electron) move and resize through _NET_WM_MOVERESIZE.
 * It carries no serial, so it is honored only while a pointer button is held. */
static bool x_button_held(struct Window *w) {
    return w->desktop->seat->pointer_state.button_count > 0 && !w->desktop->drag;
}

static void x_request_move(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, move);
    if (x_button_held(w)) fg_wl_begin_drag(w, 0);
}

static void x_request_resize(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, resize);
    struct wlr_xwayland_resize_event *e = data;
    if (e->edges && x_button_held(w)) fg_wl_begin_drag(w, e->edges);
}

/* _NET_ACTIVE_WINDOW carries no token: an X11 window comes forward on its own request only right after the user
 * clicked or pressed Enter elsewhere (a link or "Open in File Manager" handed to an app that is running), or
 * clicked a notification banner or shell panel (activation.c). */
static void x_request_activate(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, x_activate);
    struct Desktop *d = w->desktop;
    if (!w->mapped || w == d->focused || !fg_wl_activation_allowed(d, false, false, false)) return;
    fg_wl_focus(d, w);
}

void fg_wl_new_xwindow(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, xwayland);
    struct wlr_xwayland_surface *s = data;
    struct Window *w = create_window(d);
    if (!w) return;
    w->x11 = s;
    watch(&s->events.associate, &w->associate, x_associate);
    watch(&s->events.dissociate, &w->dissociate, x_dissociate);
    watch(&s->events.request_configure, &w->configure, x_configure);
    watch(&s->events.set_geometry, &w->geometry, x_geometry);
    watch(&s->events.request_minimize, &w->minimize, minimize_request);
    watch(&s->events.request_maximize, &w->maximize, maximize);
    watch(&s->events.request_fullscreen, &w->fullscreen, fullscreen);
    watch(&s->events.request_move, &w->move, x_request_move);
    watch(&s->events.request_resize, &w->resize, x_request_resize);
    watch(&s->events.request_activate, &w->x_activate, x_request_activate);
    watch(&s->events.destroy, &w->destroy, window_destroy);
    fg_wl_pip_watch(w);
}

struct Window *fg_wl_window_for_surface(struct Desktop *d, struct wlr_surface *surface) {
    if (!surface) return NULL;
    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    struct Window *w;
    wl_list_for_each(w, &d->views, link)
        if (w->mapped && fg_wl_surface(w) == root) return w;
    return NULL;
}
