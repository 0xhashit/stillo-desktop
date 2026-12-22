/* Picture in picture and the window menu in the Wayland compositor.
 * A pinned window lives in d->pinned, above ordinary and fullscreen windows and outside every workspace subtree,
 * so it stays visible on each workspace. It keeps to a corner of its display's work area: moving or resizing it
 * ends with a snap to the nearest corner, and a client that picks another size is kept against that corner. */
#include "motion.h"
#include <glib.h>
#include <wlr/util/log.h>

static FgRect area_of(struct Window *w, FgRect box) {
    return fg_wl_area(w->desktop, box.x + box.width / 2., box.y + box.height / 2., true);
}

static void leave_fixed(struct Window *w) {
    w->fixed = false;
    w->zone = FG_ZONE_NONE;
    if (w->xdg) {
        wlr_xdg_toplevel_set_tiled(w->xdg, 0);
        wlr_xdg_toplevel_set_maximized(w->xdg, false);
        wlr_xdg_toplevel_set_fullscreen(w->xdg, false);
    } else {
        wlr_xwayland_surface_set_maximized(w->x11, false, false);
        wlr_xwayland_surface_set_fullscreen(w->x11, false);
    }
}

static const char *name_of(struct Window *w) {
    if (w->xdg) return w->xdg->app_id ? w->xdg->app_id : "window";
    return w->x11->class ? w->x11->class : "X11 window";
}

/* shrink: a window the person pins shrinks into the corner; a browser's own player keeps its size. */
static void enter(struct Window *w, bool shrink) {
    struct Desktop *d = w->desktop;
    FgRect box = fg_wl_geometry(w), area = area_of(w, box);
    w->pip_restore = w->fixed && w->restore.width > 0 ? w->restore : box;
    if (w->fixed) leave_fixed(w);
    fg_workspace_forget(&d->ws, w);
    w->workspace = FG_WORKSPACE_ALL;
    w->pip = true;
    w->pip_corner = FG_PIP_BOTTOM_RIGHT;
    int width = box.width, height = box.height;
    if (shrink) fg_pip_size(area, w->pip_restore.width, w->pip_restore.height, &width, &height);
    wlr_scene_node_reparent(&w->tree->node, d->pinned);
    wlr_scene_node_raise_to_top(&w->tree->node);
    fg_wl_place(w, fg_pip_anchor(area, width, height, w->pip_corner));
    if (w->x11) {
        wlr_xwayland_surface_set_above(w->x11, true);
        wlr_xwayland_surface_set_sticky(w->x11, true);
    }
    wlr_log(WLR_INFO, "Stillo picture in picture on for %s", name_of(w));
}

static void leave(struct Window *w) {
    struct Desktop *d = w->desktop;
    w->pip = false;
    w->workspace = d->ws.current;
    wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, false));
    FgRect back = w->pip_restore;
    /* Come back on the display the small window was on, where the person is looking. */
    FgRect here = area_of(w, fg_wl_geometry(w)), there = area_of(w, back);
    if (here.x != there.x || here.y != there.y) {
        back.x = here.x + MAX(0, (here.width - back.width) / 2);
        back.y = here.y + MAX(0, (here.height - back.height) / 2);
    }
    fg_wl_place(w, back);
    if (w->x11) {
        wlr_xwayland_surface_set_above(w->x11, false);
        wlr_xwayland_surface_set_sticky(w->x11, false);
    }
    if (d->focused == w) fg_workspace_remember(&d->ws, w->workspace, w);
    wlr_log(WLR_INFO, "Stillo picture in picture off for %s", name_of(w));
}

void fg_wl_pip(struct Window *w, bool on) {
    if (!w || !w->mapped || w->pip == on || (w->x11 && w->x11->override_redirect) || w->desktop->locked) return;
    struct Desktop *d = w->desktop;
    fg_wl_motion_cancel(w);
    if (d->drag == w) d->drag = NULL;
    fg_wl_snap_preview(d, FG_ZONE_NONE, 0, 0, NULL);
    if (w->minimized) fg_wl_minimize(w, false, false);
    if (w->aside) fg_wl_aside_return(w);
    if (on) enter(w, true);
    else leave(w);
    fg_wl_toplevel_sync(w);
    fg_wl_corners_refresh(w);
    fg_wl_borders_refresh(w);
}

/* After a move or resize: snap to the nearest corner of the display it was left on. */
void fg_wl_pip_settle(struct Window *w) {
    if (!w || !w->pip) return;
    FgRect box = fg_wl_geometry(w), area = area_of(w, box);
    w->pip_corner = fg_pip_nearest(area, box);
    fg_wl_place(w, fg_pip_anchor(area, box.width, box.height, w->pip_corner));
}

/* An X11 client's own configure request, kept against the window's corner. */
FgRect fg_wl_pip_adjust(struct Window *w, FgRect requested) {
    if (!w->pip || w->desktop->drag == w) return requested;
    return fg_pip_anchor(area_of(w, fg_wl_geometry(w)), requested.width, requested.height, w->pip_corner);
}

/* An xdg client may answer with another size than asked (its minimum size, for example). */
void fg_wl_pip_commit(struct Window *w) {
    if (!w->pip || !w->mapped || w->desktop->drag == w) return;
    FgRect box = fg_wl_geometry(w);
    FgRect r = fg_pip_anchor(area_of(w, box), box.width, box.height, w->pip_corner);
    if (r.x != box.x || r.y != box.y) wlr_scene_node_set_position(&w->tree->node, r.x + w->slide_x, r.y + w->slide_y);
}

/* Browsers open their players as windows titled "Picture-in-Picture"; X11 apps may ask to stay above. */
void fg_wl_pip_mapped(struct Window *w) {
    if (w->pip || (w->x11 && w->x11->override_redirect)) return;
    const char *title = w->xdg ? w->xdg->title : w->x11->title;
    if (!fg_pip_title(title) && !(w->x11 && w->x11->above)) return;
    enter(w, false);
    fg_wl_toplevel_sync(w);
}

/* ---- The window menu ---- */

static int menu_ready(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct Desktop *d = data;
    if (d->menu_source) wl_event_source_remove(d->menu_source);
    d->menu_source = NULL;
    FgMenuAction action = fg_window_menu_read(fd);
    struct Window *w = d->menu_window;
    d->menu_window = NULL;
    if (!w || !w->mapped || d->locked) return 0;
    FgRect box = fg_wl_geometry(w);
    switch (action) {
    case FG_MENU_PIP: fg_wl_pip(w, !w->pip); break;
    case FG_MENU_MINIMIZE: fg_wl_minimize(w, true, true); break;
    case FG_MENU_MAXIMIZE:
        if (w->fixed && w->zone == FG_ZONE_MAXIMIZE) fg_wl_restore(w);
        else fg_wl_snap(w, FG_ZONE_MAXIMIZE, box.x + box.width / 2., box.y + box.height / 2.);
        break;
    case FG_MENU_CLOSE:
        if (w->xdg) wlr_xdg_toplevel_send_close(w->xdg);
        else wlr_xwayland_surface_close(w->x11);
        break;
    case FG_MENU_NONE: break;
    }
    return 0;
}

static void open_menu(struct Window *w, double x, double y) {
    struct Desktop *d = w->desktop;
    if (d->locked || d->overview) return;
    if (d->menu_source) wl_event_source_remove(d->menu_source);
    d->menu_source = NULL;
    unsigned flags = (w->pip ? FG_MENU_IS_PIP : 0) | (w->fixed && w->zone == FG_ZONE_MAXIMIZE ? FG_MENU_IS_MAXIMIZED : 0);
    int fd = fg_window_menu_open((int)x, (int)y, flags);
    d->menu_window = fd >= 0 ? w : NULL;
    if (fd >= 0)
        d->menu_source = wl_event_loop_add_fd(wl_display_get_event_loop(d->display), fd,
                                              WL_EVENT_READABLE | WL_EVENT_HANGUP, menu_ready, d);
}

static void show_window_menu(struct wl_listener *listener, void *data) {
    struct Window *w = wl_container_of(listener, w, window_menu);
    struct wlr_xdg_toplevel_show_window_menu_event *e = data;
    if (!w->mapped) return;
    /* x and y are relative to the window geometry, which is where the window's node sits. */
    open_menu(w, w->tree->node.x + e->x, w->tree->node.y + e->y);
}

static void request_above(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, request_above);
    if (!w->mapped || w->x11->above == w->pip) return;
    if (w->x11->above) enter(w, false);
    else leave(w);
    fg_wl_toplevel_sync(w);
}

void fg_wl_pip_watch(struct Window *w) {
    if (w->xdg) watch(&w->xdg->events.request_show_window_menu, &w->window_menu, show_window_menu);
    else watch(&w->x11->events.request_above, &w->request_above, request_above);
}

void fg_wl_pip_forget(struct Window *w) {
    if (w->xdg) wl_list_remove(&w->window_menu.link);
    else wl_list_remove(&w->request_above.link);
    if (w->desktop->menu_window == w) w->desktop->menu_window = NULL;
}
