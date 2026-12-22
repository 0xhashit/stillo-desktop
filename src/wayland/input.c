#include "internal.h"
#include "../core/double-tap.h"
#include "../core/banner-hover.h"
#include <linux/input-event-codes.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/sockios.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/backend/session.h>
#include <wlr/util/edges.h>
#include <xkbcommon/xkbcommon.h>
#include <gio/gio.h>
#include <glib.h>
#include <stdio.h>

struct Keyboard {
    struct Desktop *desktop;
    struct wlr_keyboard *keyboard;
    struct wl_list link;
    struct wl_listener key, modifiers, destroy;
    bool super_alone, handled[KEY_MAX + 1];
    FgDoubleTap double_shift; /* the agent overlay */
};

/* A client that stops reading (busy, frozen, stopped in a debugger) still gets every pointer motion, and a
 * 1000 Hz mouse writes about 30 KiB a second into its connection. libwayland drops the client once 1 MiB is
 * queued, so an app that hung for half a minute under a moving pointer was disconnected and died. While the
 * kernel queue to the focused client is backed up, motion is held back instead: positions are absolute, so
 * only the newest one matters, and it is sent before the next button or scroll so a click lands where the
 * pointer really is. Buttons, scrolling, enter and leave are never held back. */
#define FG_POINTER_BACKLOG (128 * 1024)

static bool pointer_client_backed_up(struct Desktop *d) {
    struct wlr_seat_client *client = d->seat->pointer_state.focused_client;
    if (!client) return false;
    int queued = 0;
    return ioctl(wl_client_get_fd(client->client), SIOCOUTQ, &queued) == 0 && queued > FG_POINTER_BACKLOG;
}

static void pointer_motion(struct Desktop *d, uint32_t time, double sx, double sy) {
    if (pointer_client_backed_up(d)) {
        d->motion_owed = true;
        d->owed_surface = d->seat->pointer_state.focused_surface;
        d->owed_sx = sx;
        d->owed_sy = sy;
        d->skip_pointer_frame = true;
        return;
    }
    d->motion_owed = false;
    d->skip_pointer_frame = false;
    wlr_seat_pointer_notify_motion(d->seat, time, sx, sy);
}

static void pay_owed_motion(struct Desktop *d, uint32_t time) {
    d->skip_pointer_frame = false;
    if (!d->motion_owed) return;
    d->motion_owed = false;
    if (d->seat->pointer_state.focused_surface && d->seat->pointer_state.focused_surface == d->owed_surface)
        wlr_seat_pointer_notify_motion(d->seat, time, d->owed_sx, d->owed_sy);
}

/* A press that went to a client must reach it as a release too, whatever opened in between (the overview, the
 * lock screen): the seat otherwise keeps the button counted as held, and its implicit grab then keeps every
 * later motion on the surface that got the press, so no other window or panel saw the pointer. */
static bool seat_holds_button(struct Desktop *d, uint32_t button) {
    for (size_t i = 0; i < d->seat->pointer_state.button_count; ++i)
        if (d->seat->pointer_state.buttons[i].button == button) return true;
    return false;
}

static struct Window *window_for(struct Desktop *d, struct wlr_scene_node *node) {
    for (; node; node = node->parent ? &node->parent->node : NULL) {
        struct Window *w;
        wl_list_for_each(w, &d->views, link) {
            if (&w->tree->node == node) return w;
        }
    }
    return NULL;
}

static struct wlr_surface *hit(struct Desktop *d, double *sx, double *sy,
                                struct Window **window) {
    struct wlr_scene_node *node = wlr_scene_node_at(&d->scene->tree.node,
        d->cursor->x, d->cursor->y, sx, sy);
    *window = window_for(d, node);
    if (!node || node->type != WLR_SCENE_NODE_BUFFER) return NULL;
    struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
    struct wlr_scene_surface *s = wlr_scene_surface_try_from_buffer(buffer);
    return s ? s->surface : fg_wl_corner_surface(buffer, sx, sy);
}

// The bar, dock and their menus stay usable above an open overview.
static bool on_overview_panel(struct Desktop *d) {
    double sx, sy;
    struct wlr_scene_node *node = wlr_scene_node_at(&d->scene->tree.node, d->cursor->x, d->cursor->y, &sx, &sy);
    for (; node; node = node->parent ? &node->parent->node : NULL) {
        if (node == &d->overview_panels->node) return true;
    }
    return false;
}

/* The topmost window at x whose top edge reaches the top of the work area: maximized, snapped to full height, or
 * one the app sized and placed against the bar itself (Electron apps restore their own bounds). */
static struct Window *window_under_bar(struct Desktop *d, double x, double y) {
    FgRect area = fg_wl_area(d, x, y, true);
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (!fg_wl_shown(w) || w->pip || !fg_wl_on_workspace(w) ||
            (w->x11 ? w->x11->override_redirect || w->x11->fullscreen : w->xdg->current.fullscreen)) continue;
        FgRect r = fg_wl_geometry(w);
        if (x >= r.x && x < r.x + r.width && r.y <= area.y + 2 && r.y + r.height > area.y + 2) return w;
    }
    return NULL;
}

/* Dragging down out of the top bar picks up the window below it, as its own title bar would (macOS, GNOME). */
static bool drag_from_bar(struct Desktop *d) {
    if (!d->bar_press || d->drag) return false;
    FgRect area = fg_wl_area(d, d->bar_x, d->bar_y, true);
    if (d->cursor->y < area.y + 2 && d->cursor->y - d->bar_y < 12) return false;
    d->bar_press = false;
    struct Window *w = window_under_bar(d, d->bar_x, area.y);
    if (!w) return false;
    /* The bar already got the press, so end it there now: first move the pointer far outside the bar, so its
     * button sees a release away from itself and does not fire, then release, then leave. Without the release
     * the seat and the shell's toolkit kept the button counted as held: the shell treated every later pointer
     * entry as part of that press, so the dock's edge stopped reacting until the next click. */
    uint32_t now = (uint32_t)(g_get_monotonic_time() / 1000);
    wlr_seat_pointer_notify_motion(d->seat, now, -10000, -10000);
    wlr_seat_pointer_notify_button(d->seat, now, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_clear_focus(d->seat);
    fg_wl_focus(d, w);
    fg_wl_begin_drag(w, 0);
    d->swallowed_button = BTN_LEFT; /* the real release only ends the drag */
    return true;
}

/* Ends a window move or resize. A drop snaps to the zone under the pointer; a drag cut short by the overview
 * leaves the window where it is. */
static void finish_drag(struct Desktop *d, bool drop) {
    struct Window *w = d->drag;
    d->drag = NULL;
    if (d->resize_edges) {
        if (w->xdg) wlr_xdg_toplevel_set_resizing(w->xdg, false);
        fg_wl_pip_settle(w);
    } else if (w->pip) {
        fg_wl_pip_settle(w);
    } else {
        FgRect out = fg_wl_area(d, d->cursor->x, d->cursor->y, false);
        FgZone zone = drop ? fg_drag_zone(out, fg_wl_shared_edges(d, d->cursor->x, d->cursor->y),
                                          d->cursor->x, d->cursor->y) : FG_ZONE_NONE;
        fg_wl_snap_preview(d, FG_ZONE_NONE, 0, 0, NULL);
        fg_wl_snap(w, zone, d->cursor->x, d->cursor->y);
    }
}

/* ---- Banners the pointer rests on (../core/banner-hover.h) ----
 * dunst's banners are one layer surface named "notifications". The wait starts when the pointer reaches
 * them; moving within them does not restart it. A click on a banner stops it until the pointer leaves, so a
 * banner being clicked, or one whose action menu is open, is not closed under the person's hand. */

static struct wl_event_source *banner_timer;
static bool banner_over, banner_touched;

static bool is_banner(struct wlr_surface *s) {
    struct wlr_layer_surface_v1 *layer = s ? wlr_layer_surface_v1_try_from_wlr_surface(wlr_surface_get_root_surface(s)) : NULL;
    return layer && layer->namespace && strcmp(layer->namespace, "notifications") == 0;
}

static void cursor_update(struct Desktop *d, uint32_t time);

static int banner_dwell(void *data) {
    struct Desktop *d = data;
    uint32_t now = (uint32_t)(g_get_monotonic_time() / 1000);
    cursor_update(d, now); /* the banners may have moved or closed under a still pointer */
    struct wlr_surface *s = d->seat->pointer_state.focused_surface;
    if (!banner_over || banner_touched || !is_banner(s) || d->seat->pointer_state.button_count || d->locked ||
        d->drag || !fg_banner_hover_dismisses())
        return 0;
    /* dunst closes the banner under the pointer on a right click (mouse_right_click = close_current). */
    wlr_seat_pointer_notify_button(d->seat, now, BTN_RIGHT, WL_POINTER_BUTTON_STATE_PRESSED);
    wlr_seat_pointer_notify_frame(d->seat);
    wlr_seat_pointer_notify_button(d->seat, now, BTN_RIGHT, WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_frame(d->seat);
    /* The stack closes up: a banner that slides under the pointer gets a wait of its own. */
    wl_event_source_timer_update(banner_timer, FG_BANNER_DWELL_MS);
    return 0;
}

static void banner_hover(struct Desktop *d, struct wlr_surface *s) {
    bool over = is_banner(s);
    if (over == banner_over) return;
    banner_over = over;
    banner_touched = false;
    if (!banner_timer) banner_timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), banner_dwell, d);
    if (banner_timer)
        wl_event_source_timer_update(banner_timer, over && fg_banner_hover_dismisses() ? FG_BANNER_DWELL_MS : 0);
}

static void cursor_update(struct Desktop *d, uint32_t time) {
    d->tray_focus = false;
    if (drag_from_bar(d)) return;
    /* Super tapped mid-drag opens the overview; the window would otherwise keep following a pointer whose
     * button was released inside the overview, until the next click. */
    if (d->drag && d->overview) {
        finish_drag(d, false);
        d->swallowed_button = 0; /* its release is no overview click */
    }
    if (d->drag) {
        FgRect box = d->drag_box;
        int dx = (int)(d->cursor->x - d->drag_x), dy = (int)(d->cursor->y - d->drag_y);
        if (!d->resize_edges) {
            box.x += dx;
            box.y += dy;
        } else {
            if (d->resize_edges & WLR_EDGE_LEFT) {
                if (dx >= box.width) dx = box.width - 1;
                box.x += dx; box.width -= dx;
            } else if (d->resize_edges & WLR_EDGE_RIGHT) box.width += dx;
            if (d->resize_edges & WLR_EDGE_TOP) {
                if (dy >= box.height) dy = box.height - 1;
                box.y += dy; box.height -= dy;
            } else if (d->resize_edges & WLR_EDGE_BOTTOM) box.height += dy;
        }
        fg_wl_place(d->drag, box);
        if (!d->resize_edges && !d->drag->pip) {
            FgRect out = fg_wl_area(d, d->cursor->x, d->cursor->y, false);
            FgZone zone = fg_drag_zone(out, fg_wl_shared_edges(d, d->cursor->x, d->cursor->y),
                                       d->cursor->x, d->cursor->y);
            fg_wl_snap_preview(d, zone, d->cursor->x, d->cursor->y, d->drag);
        }
        return;
    }
    double sx, sy;
    struct Window *w;
    struct wlr_surface *s = hit(d, &sx, &sy, &w);
    if (d->locked) {
        if (fg_wl_is_lock_surface(d, s)) {
            wlr_seat_pointer_enter(d->seat, s, sx, sy);
            wlr_seat_pointer_send_motion(d->seat, time, sx, sy);
        } else {
            wlr_seat_pointer_clear_focus(d->seat);
        }
        return;
    }
    if (d->switcher && fg_wl_switcher_pointer(d)) {
        wlr_seat_pointer_notify_clear_focus(d->seat);
        wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
        return;
    }
    if (d->overview)
        fg_wl_overview_hover(d);
    if (d->overview && !fg_wl_on_search(d, s) && !on_overview_panel(d)) s = NULL;
    struct wlr_surface *held = d->seat->pointer_state.focused_surface;
    if (held && d->seat->pointer_state.button_count && !wlr_seat_pointer_has_grab(d->seat)) {
        /* Implicit grab: while a button is held, the surface it was pressed on keeps the pointer,
         * even over a panel or another window, so it also gets the release (dragging in Settings). */
        pointer_motion(d, time, d->cursor->x - d->press_origin_x, d->cursor->y - d->press_origin_y);
        return;
    }
    if (fg_wl_decor_motion(d)) return; /* over, or dragging from, a title bar we draw */
    banner_hover(d, s);
    if (s) {
        wlr_seat_pointer_notify_enter(d->seat, s, sx, sy);
        pointer_motion(d, time, sx, sy);
    } else {
        wlr_seat_pointer_notify_clear_focus(d->seat);
        wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
    }
}

/* After a pointer move. A locked pointer sends no motion at all, and a confined one stays on its surface: hit
 * testing is skipped there, since at the surface's very edge it can find the window's border or title bar instead
 * and take the pointer away from the game. */
static void constrained_update(struct Desktop *d, uint32_t time, bool constrained, double ox, double oy) {
    if (!constrained) {
        cursor_update(d, time);
        if (!d->constraint) fg_wl_constraint_update(d); /* a confine waits until the pointer enters its region */
        return;
    }
    if (d->constraint->type == WLR_POINTER_CONSTRAINT_V1_CONFINED)
        pointer_motion(d, time, d->cursor->x - ox, d->cursor->y - oy);
}

static void motion(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, motion);
    struct wlr_pointer_motion_event *e = data;
    fg_wl_lock_activity(d);
    double dx = e->delta_x, dy = e->delta_y, ox, oy;
    bool constrained = fg_wl_constrain_motion(d, e->time_msec, dx, dy, e->unaccel_dx, e->unaccel_dy, &dx, &dy, &ox, &oy);
    if (dx != 0 || dy != 0) wlr_cursor_move(d->cursor, &e->pointer->base, dx, dy);
    constrained_update(d, e->time_msec, constrained, ox, oy);
    fg_wl_hot_corners_motion(d);
}

void fg_wl_pointer_refresh(struct Desktop *d) {
    cursor_update(d, (uint32_t)(g_get_monotonic_time() / 1000));
    if (!d->locked) wlr_seat_pointer_notify_frame(d->seat);
}

static void absolute(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, absolute);
    struct wlr_pointer_motion_absolute_event *e = data;
    fg_wl_lock_activity(d);
    /* Absolute devices (a VM's tablet, a touchscreen) report positions; games still get relative motion, measured
     * from the device's last position rather than from a locked pointer that stays put. */
    double lx, ly;
    wlr_cursor_absolute_to_layout_coords(d->cursor, &e->pointer->base, e->x, e->y, &lx, &ly);
    double rel_dx = d->have_absolute ? lx - d->last_abs_x : 0, rel_dy = d->have_absolute ? ly - d->last_abs_y : 0;
    d->have_absolute = true;
    d->last_abs_x = lx;
    d->last_abs_y = ly;
    double dx = lx - d->cursor->x, dy = ly - d->cursor->y, ox, oy;
    bool constrained = fg_wl_constrain_motion(d, e->time_msec, rel_dx, rel_dy, rel_dx, rel_dy, &dx, &dy, &ox, &oy);
    if (!constrained) wlr_cursor_warp_absolute(d->cursor, &e->pointer->base, e->x, e->y);
    else if (dx != 0 || dy != 0) wlr_cursor_move(d->cursor, &e->pointer->base, dx, dy);
    constrained_update(d, e->time_msec, constrained, ox, oy);
    fg_wl_hot_corners_motion(d);
}

static void button(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, button);
    struct wlr_pointer_button_event *e = data;
    fg_wl_lock_activity(d);
    if (d->tray_focus) cursor_update(d, e->time_msec);
    bool released = e->state == WL_POINTER_BUTTON_STATE_RELEASED;
    if (d->locked) {
        struct wlr_surface *surface = d->seat->pointer_state.focused_surface;
        if (released && seat_holds_button(d, e->button)) {
            wlr_seat_pointer_notify_button(d->seat, e->time_msec, e->button, e->state);
            return;
        }
        if (fg_wl_is_lock_surface(d, surface)) {
            if (e->state == WL_POINTER_BUTTON_STATE_PRESSED) fg_wl_enter(d, surface);
            wlr_seat_pointer_send_button(d->seat, e->time_msec, e->button, e->state);
        }
        return;
    }
    pay_owed_motion(d, e->time_msec);
    if (!released && banner_over) banner_touched = true;
    if (d->switcher && !released && fg_wl_switcher_button(d, true)) {
        d->swallowed_button = e->button; /* its release goes nowhere either */
        return;
    }
    if (d->overview && d->seat->pointer_state.focused_surface &&
        (fg_wl_on_search(d, d->seat->pointer_state.focused_surface) || on_overview_panel(d))) {
        wlr_seat_pointer_notify_button(d->seat, e->time_msec, e->button, e->state);
        return;
    }
    if (d->overview && released && d->drag) {
        finish_drag(d, false); /* Super was tapped mid-drag: the release inside the overview ends it */
        if (d->swallowed_button == e->button) {
            d->swallowed_button = 0;
            return;
        }
    }
    if (d->overview && released && seat_holds_button(d, e->button)) {
        wlr_seat_pointer_notify_button(d->seat, e->time_msec, e->button, e->state);
        if (d->swallowed_button != e->button) return;
    }
    if (d->overview) {
        if (e->state == WL_POINTER_BUTTON_STATE_PRESSED && e->button == BTN_LEFT) {
            d->swallowed_button = e->button;
            fg_wl_overview_click(d);
        } else if (e->state == WL_POINTER_BUTTON_STATE_RELEASED && e->button == BTN_LEFT &&
                   d->swallowed_button == BTN_LEFT) {
            d->swallowed_button = 0;
            fg_wl_overview_release(d);
        }
        return;
    }
    if (e->state == WL_POINTER_BUTTON_STATE_PRESSED && !d->seat->pointer_state.button_count) {
        d->press_origin_x = d->cursor->x - d->seat->pointer_state.sx;
        d->press_origin_y = d->cursor->y - d->seat->pointer_state.sy;
    }
    if (e->state == WL_POINTER_BUTTON_STATE_PRESSED && e->button == BTN_LEFT && !d->keyboard_panel &&
        fg_wl_decor_press(d, e->time_msec)) {
        d->swallowed_button = e->button;
        return;
    }
    if (e->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        struct Keyboard *k;
        wl_list_for_each(k, &d->keyboards, link) k->super_alone = false;
        struct Window *w;
        double sx, sy;
        struct wlr_surface *s = hit(d, &sx, &sy, &w);
        struct wlr_keyboard *kb = wlr_seat_get_keyboard(d->seat);
        /* A click outside the agent overlay's panel (it takes clicks only there) gives the keyboard back to the
         * windows, which closes the overlay. A window click does that through fg_wl_focus below. */
        struct wlr_surface *held = d->seat->keyboard_state.focused_surface;
        struct wlr_layer_surface_v1 *held_layer = held ? wlr_layer_surface_v1_try_from_wlr_surface(held) : NULL;
        if (!w && s != held && !d->keyboard_panel && held_layer && held_layer->namespace &&
            strcmp(held_layer->namespace, "stillo-agent") == 0)
            fg_wl_refocus(d);
        if (w && !d->keyboard_panel) {
            d->window_press_usec = g_get_monotonic_time();
            fg_wl_focus(d, w);
            if (kb && (wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_LOGO) &&
                (e->button == BTN_LEFT || e->button == BTN_RIGHT)) {
                fg_wl_begin_drag(w, e->button == BTN_LEFT ? 0 : WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM);
                d->swallowed_button = e->button;
                return;
            }
        } else if (s && !d->keyboard_panel) {
            struct wlr_layer_surface_v1 *layer = wlr_layer_surface_v1_try_from_wlr_surface(s);
            if (layer) d->layer_press_usec = g_get_monotonic_time();
            else d->window_press_usec = g_get_monotonic_time();  /* an app's menu (xdg popup) */
            if (layer && layer->current.keyboard_interactive) fg_wl_enter(d, s);
            if (layer && e->button == BTN_LEFT && layer->namespace && strcmp(layer->namespace, "stillo-bar") == 0) {
                d->bar_press = true;
                d->bar_x = d->cursor->x;
                d->bar_y = d->cursor->y;
            }
        }
    } else if (d->drag && (!d->swallowed_button || d->swallowed_button == e->button)) {
        finish_drag(d, true);
    }
    if (e->state == WL_POINTER_BUTTON_STATE_RELEASED && e->button == BTN_LEFT) {
        d->bar_press = false;
        fg_wl_decor_release(d);
    }
    if (e->state == WL_POINTER_BUTTON_STATE_RELEASED && d->swallowed_button == e->button) {
        d->swallowed_button = 0;
        cursor_update(d, e->time_msec);
        return;
    }
    wlr_seat_pointer_notify_button(d->seat, e->time_msec, e->button, e->state);
}

static void axis(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, axis);
    struct wlr_pointer_axis_event *e = data;
    fg_wl_lock_activity(d);
    if (d->tray_focus) cursor_update(d, e->time_msec);
    if (!d->locked) pay_owed_motion(d, e->time_msec);
    if (d->locked) {
        if (fg_wl_is_lock_surface(d, d->seat->pointer_state.focused_surface))
            wlr_seat_pointer_send_axis(d->seat, e->time_msec, e->orientation, e->delta,
                                       e->delta_discrete, e->source, e->relative_direction);
        return;
    }
    wlr_seat_pointer_notify_axis(d->seat, e->time_msec, e->orientation, e->delta,
                                  e->delta_discrete, e->source, e->relative_direction);
}

static void frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, frame);
    if (d->locked) {
        if (fg_wl_is_lock_surface(d, d->seat->pointer_state.focused_surface))
            wlr_seat_pointer_send_frame(d->seat);
    } else if (d->skip_pointer_frame) {
        d->skip_pointer_frame = false; /* the frame would only have closed a held-back motion */
    } else wlr_seat_pointer_notify_frame(d->seat);
}

static void set_cursor(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *e = data;
    if (d->constraint && d->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) return; /* stays hidden */
    if (e->seat_client == d->seat->pointer_state.focused_client)
        wlr_cursor_set_surface(d->cursor, e->surface, e->hotspot_x, e->hotspot_y);
}

/* Chromium, Electron, Qt 6 and GTK 4 name their pointer by shape (cursor-shape-v1) instead of sending an image.
 * Without this they can be left with no pointer over their windows. */
static void set_cursor_shape(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, set_cursor_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
    if (d->constraint && d->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) return;
    if (e->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER ||
        e->seat_client != d->seat->pointer_state.focused_client) return;
    const char *name = wlr_cursor_shape_v1_name(e->shape);
    /* Older XCursor themes may predate the two version 2 names. */
    if (e->shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK && !wlr_xcursor_manager_get_xcursor(d->xcursors, name, 1))
        name = "help";
    if (e->shape == WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE && !wlr_xcursor_manager_get_xcursor(d->xcursors, name, 1))
        name = "move";
    wlr_cursor_set_xcursor(d->cursor, d->xcursors, name);
}

static void set_selection(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, set_selection);
    struct wlr_seat_request_set_selection_event *e = data;
    if (!d->locked) wlr_seat_set_selection(d->seat, e->source, e->serial);
}

static void set_primary_selection(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, set_primary_selection);
    struct wlr_seat_request_set_primary_selection_event *e = data;
    if (!d->locked) wlr_seat_set_primary_selection(d->seat, e->source, e->serial);
}

static void run_action(struct Desktop *d, int action) {
    struct Window *w = d->focused;
    FgRect box = w ? fg_wl_geometry(w) : (FgRect){0};
    double cx = box.x + box.width / 2., cy = box.y + box.height / 2.;
    static const FgZone tiles[] = {FG_ZONE_TOP_LEFT, FG_ZONE_TOP_RIGHT, FG_ZONE_BOTTOM_LEFT, FG_ZONE_BOTTOM_RIGHT,
                                   FG_ZONE_LEFT_THIRD, FG_ZONE_CENTER_THIRD, FG_ZONE_RIGHT_THIRD,
                                   FG_ZONE_LEFT_TWO_THIRDS, FG_ZONE_RIGHT_TWO_THIRDS};
    switch (action) {
    case FG_ACT_OVERVIEW: fg_wl_overview_toggle(d); return;
    case FG_ACT_TERMINAL: fg_launch_terminal(); return;
    case FG_ACT_AGENT_TRANSLATE: fg_agent_translate(); return;
    case FG_ACT_LOCK: fg_lock_session(); return;
    case FG_ACT_SCREENSHOT_UI: fg_launch_screenshot("--ui"); return;
    case FG_ACT_SCREENSHOT_SCREEN: fg_launch_screenshot("--screen"); return;
    case FG_ACT_SCREENSHOT_WINDOW: fg_launch_screenshot("--window"); return;
    case FG_ACT_SCREENSHOT_AREA: fg_launch_screenshot("--area"); return;
    case FG_ACT_SCREEN_RECORD: fg_launch_screenshot("--record"); return;
    case FG_ACT_SWITCH_WINDOWS: case FG_ACT_SWITCH_GROUP: /* reached without held modifiers: switch at once */
        fg_wl_switcher_open(d, action == FG_ACT_SWITCH_GROUP, false, 0);
        return;
    case FG_ACT_SHOW_DESKTOP: case FG_ACT_SHOW_DESKTOP_DISPLAY:
        fg_wl_aside_toggle(d, action == FG_ACT_SHOW_DESKTOP_DISPLAY);
        return;
    case FG_ACT_WORKSPACE_PREV: case FG_ACT_WORKSPACE_NEXT:
        fg_wl_sync_workspace_count(d);
        fg_wl_switch_workspace(d, fg_workspace_step(&d->ws, d->ws.current, action == FG_ACT_WORKSPACE_NEXT ? 1 : -1));
        return;
    default: break;
    }
    if (action >= FG_ACT_WORKSPACE_1 && action < FG_ACT_MOVE_1) {
        fg_wl_sync_workspace_count(d);
        if ((unsigned)(action - FG_ACT_WORKSPACE_1) < d->ws.count)
            fg_wl_switch_workspace(d, (unsigned)(action - FG_ACT_WORKSPACE_1));
        return;
    }
    if (!w) return;
    if (action >= FG_ACT_MOVE_1) {
        fg_wl_sync_workspace_count(d);
        if ((unsigned)(action - FG_ACT_MOVE_1) < d->ws.count) fg_wl_move_to_workspace(w, (unsigned)(action - FG_ACT_MOVE_1));
        return;
    }
    switch (action) {
    case FG_ACT_MOVE_PREV: case FG_ACT_MOVE_NEXT:
        fg_wl_sync_workspace_count(d);
        fg_wl_move_to_workspace(w, fg_workspace_step(&d->ws, w->workspace, action == FG_ACT_MOVE_NEXT ? 1 : -1));
        break;
    case FG_ACT_CLOSE:
        if (w->xdg) wlr_xdg_toplevel_send_close(w->xdg);
        else wlr_xwayland_surface_close(w->x11);
        break;
    case FG_ACT_MINIMIZE: fg_wl_minimize(w, true, true); break;
    case FG_ACT_SNAP_LEFT: fg_wl_snap(w, FG_ZONE_LEFT, cx, cy); break;
    case FG_ACT_SNAP_RIGHT: fg_wl_snap(w, FG_ZONE_RIGHT, cx, cy); break;
    case FG_ACT_MAXIMIZE: fg_wl_snap(w, FG_ZONE_MAXIMIZE, cx, cy); break;
    case FG_ACT_RESTORE: fg_wl_restore(w); break;
    case FG_ACT_PIP: fg_wl_pip(w, !w->pip); break;
    case FG_ACT_TILE_TOP_LEFT: case FG_ACT_TILE_TOP_RIGHT: case FG_ACT_TILE_BOTTOM_LEFT: case FG_ACT_TILE_BOTTOM_RIGHT:
    case FG_ACT_TILE_LEFT_THIRD: case FG_ACT_TILE_CENTER_THIRD: case FG_ACT_TILE_RIGHT_THIRD:
    case FG_ACT_TILE_LEFT_TWO_THIRDS: case FG_ACT_TILE_RIGHT_TWO_THIRDS:
        fg_wl_snap(w, tiles[action - FG_ACT_TILE_TOP_LEFT], cx, cy);
        break;
    }
}

void fg_wl_run_action(struct Desktop *d, int action) {
    run_action(d, action);
}

/* Keyboard layouts come from the setting GNOME uses (org.gnome.desktop.input-sources), so a person's layouts
 * and XKB options follow them into Stillo; every keyboard used to get the US layout alone. Super+Space moves to
 * the next layout, as in GNOME. */
static char keymap_applied[512];
static unsigned keymap_layouts = 1;

static bool keymap_names(char *signature, size_t size, GString *layouts, GString *variants, GString *options) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.input-sources", TRUE) : NULL;
    if (!schema) return false;
    g_autoptr(GSettings) settings = g_settings_new("org.gnome.desktop.input-sources");
    g_autoptr(GVariant) sources = g_settings_get_value(settings, "sources");
    GVariantIter iter;
    const char *type, *id;
    unsigned count = 0;
    g_variant_iter_init(&iter, sources);
    while (count < 4 && g_variant_iter_next(&iter, "(&s&s)", &type, &id)) {
        if (strcmp(type, "xkb") != 0 || !*id) continue; /* input methods (ibus) are not keyboard layouts */
        const char *plus = strchr(id, '+');
        if (count) {
            g_string_append_c(layouts, ',');
            g_string_append_c(variants, ',');
        }
        g_string_append_len(layouts, id, plus ? plus - id : (gssize)strlen(id));
        if (plus) g_string_append(variants, plus + 1);
        ++count;
    }
    g_auto(GStrv) xkb_options = g_settings_get_strv(settings, "xkb-options");
    g_autofree char *joined = g_strjoinv(",", xkb_options);
    g_string_assign(options, joined);
    keymap_layouts = MAX(count, 1u);
    snprintf(signature, size, "%s|%s|%s", layouts->str, variants->str, options->str);
    /* XKB options alone (Settings > Keyboard's Command and Option swap) still count: they apply on top of the
     * default layout. */
    return count > 0 || options->len > 0;
}

static struct xkb_keymap *configured_keymap(void) {
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return NULL;
    g_autoptr(GString) layouts = g_string_new(NULL), variants = g_string_new(NULL), options = g_string_new(NULL);
    struct xkb_keymap *keymap = NULL;
    if (keymap_names(keymap_applied, sizeof keymap_applied, layouts, variants, options)) {
        struct xkb_rule_names names = {.layout = layouts->len ? layouts->str : NULL,
                                       .variant = layouts->len ? variants->str : NULL,
                                       .options = options->len ? options->str : NULL};
        keymap = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (!keymap) g_warning("Keyboard layouts %s (%s) could not be loaded", layouts->str, variants->str);
    } else {
        keymap_applied[0] = '\0'; /* the same as refresh_keymap's signature for "no layouts set" */
    }
    if (!keymap) {
        keymap_layouts = 1;
        keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    xkb_context_unref(ctx);
    return keymap;
}

/* Called at most once a second, from key presses: a changed setting gives every keyboard the new layouts. */
static struct wl_event_source *keymap_pending;

static void apply_keymap(void *data) {
    struct Desktop *d = data;
    keymap_pending = NULL;
    struct xkb_keymap *keymap = configured_keymap();
    if (!keymap) return;
    struct Keyboard *k;
    wl_list_for_each(k, &d->keyboards, link) {
        /* A new keymap starts with every lock off, but the keyboard's lights stay as they were: keep Caps Lock and
         * Num Lock as they are, which also keeps the lights right. */
        uint32_t locked = k->keyboard->modifiers.locked;
        if (!wlr_keyboard_set_keymap(k->keyboard, keymap)) continue;
        struct wlr_keyboard_modifiers *m = &k->keyboard->modifiers;
        wlr_keyboard_notify_modifiers(k->keyboard, m->depressed, m->latched, locked, 0);
    }
    xkb_keymap_unref(keymap);
}

static void refresh_keymap(struct Desktop *d) {
    char signature[sizeof keymap_applied];
    g_autoptr(GString) layouts = g_string_new(NULL), variants = g_string_new(NULL), options = g_string_new(NULL);
    unsigned before = keymap_layouts;
    if (!keymap_names(signature, sizeof signature, layouts, variants, options)) strcpy(signature, "");
    keymap_layouts = before;
    if (strcmp(signature, keymap_applied) == 0 || keymap_pending) return;
    /* Never in the middle of a key event: wlroots re-presses the held keys into the new keymap and then applies
     * the key being handled a second time, which left Caps Lock (or Shift) on without its light. */
    keymap_pending = wl_event_loop_add_idle(wl_display_get_event_loop(d->display), apply_keymap, d);
}

static void next_layout(struct Desktop *d, struct wlr_keyboard *pressed) {
    if (keymap_layouts < 2) return;
    xkb_layout_index_t next =
        (xkb_state_serialize_layout(pressed->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE) + 1) % keymap_layouts;
    struct Keyboard *k;
    wl_list_for_each(k, &d->keyboards, link) {
        struct wlr_keyboard_modifiers *m = &k->keyboard->modifiers;
        wlr_keyboard_notify_modifiers(k->keyboard, m->depressed, m->latched, m->locked, next);
    }
}

/* A focused client may ask to receive every key, for example while recording a new shortcut. */
void fg_wl_new_inhibitor(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_keyboard_shortcuts_inhibitor_v1 *inhibitor = data;
    wlr_keyboard_shortcuts_inhibitor_v1_activate(inhibitor);
}

static bool shortcuts_inhibited(struct Desktop *d) {
    struct wlr_surface *focus = d->seat->keyboard_state.focused_surface;
    if (!focus || !d->shortcut_inhibits) return false;
    struct wlr_keyboard_shortcuts_inhibitor_v1 *inhibitor;
    wl_list_for_each(inhibitor, &d->shortcut_inhibits->inhibitors, link) {
        if (inhibitor->active && inhibitor->surface == focus && inhibitor->seat == d->seat) return true;
    }
    return false;
}

/* Shortcuts match the unshifted key so that <Super><Shift>1 works on every layout. */
static int lookup_action(struct Desktop *d, struct wlr_keyboard *kb, uint32_t code, uint32_t mods) {
    xkb_layout_index_t layout = xkb_state_key_get_layout(kb->xkb_state, code + 8);
    const xkb_keysym_t *syms;
    int count = xkb_keymap_key_get_syms_by_level(kb->keymap, code + 8, layout, 0, &syms);
    if (count < 1) return -1;
    if ((mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT) &&
        syms[0] == XKB_KEY_BackSpace) return FG_ACT_RESERVED;
    /* Preferences are read through dconf, which notices changes without a GLib main loop. */
    int64_t now = g_get_monotonic_time();
    if (!d->bindings_loaded || now - d->bindings_loaded > G_USEC_PER_SEC) {
        fg_bindings_load(&d->bindings);
        refresh_keymap(d);
        d->bindings_loaded = now;
    }
    return fg_bindings_lookup(&d->bindings, syms[0], mods);
}

static bool shortcut(struct Desktop *d, int action) {
    if (action == FG_ACT_RESERVED) { wl_display_terminate(d->display); return true; }
    if (action < 0) return false;
    if (action >= FG_ACT_COUNT) fg_run_plugin_shortcut(&d->bindings, action);
    else run_action(d, action);
    return true;
}

static void key(struct wl_listener *listener, void *data) {
    struct Keyboard *k = wl_container_of(listener, k, key);
    struct Desktop *d = k->desktop;
    struct wlr_keyboard_key_event *e = data;
    struct wlr_keyboard *kb = k->keyboard;
    wlr_seat_set_keyboard(d->seat, kb);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(kb->xkb_state, e->keycode + 8);
    bool pressed = e->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    /* Shortcuts the person let an app use everywhere (push to talk): reported, and still passed on below. */
    if (e->keycode <= KEY_MAX) fg_wl_global_keys_key(d, kb, e->keycode, pressed, e->time_msec);
    /* Enter picks a menu item or follows a link as a click does: an app it hands work to may come forward. */
    if (!d->locked && pressed && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter))
        d->window_press_usec = g_get_monotonic_time();
    /* The key that lights dark displays on the lock screen only wakes them: it is not typed. */
    if (fg_wl_lock_activity(d) && pressed)
        return;
    /* Ctrl+Alt+F1..F12 switch virtual terminals, even when locked: the lock stays on this VT. */
    if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12 && d->session) {
        if (pressed) {
            k->super_alone = false;
            if (e->keycode <= KEY_MAX) k->handled[e->keycode] = true;
            unsigned vt = sym - XKB_KEY_XF86Switch_VT_1 + 1;
            if (!wlr_session_change_vt(d->session, vt))
                g_warning("Could not switch to virtual terminal %u", vt);
            return;
        }
        if (e->keycode <= KEY_MAX && k->handled[e->keycode]) {
            k->handled[e->keycode] = false;
            return;
        }
    }
    if (d->locked) {
        k->super_alone = false;
        /* Super+Space still switches the keyboard layout, so a password can be typed in the right one. */
        if (pressed && sym == XKB_KEY_space && wlr_keyboard_get_modifiers(kb) == WLR_MODIFIER_LOGO && keymap_layouts > 1 &&
            e->keycode <= KEY_MAX) {
            k->handled[e->keycode] = true;
            next_layout(d, kb);
            return;
        }
        if (e->keycode <= KEY_MAX && k->handled[e->keycode] && !pressed) {
            k->handled[e->keycode] = false;
            return;
        }
        if (e->keycode <= KEY_MAX) k->handled[e->keycode] = false;
        if (fg_wl_is_lock_surface(d, d->seat->keyboard_state.focused_surface))
            wlr_seat_keyboard_send_key(d->seat, e->time_msec, e->keycode, e->state);
        return;
    }
    /* While the window switcher is open, its keys go to it and never to the focused app. */
    if (d->switcher) {
        if (pressed && e->keycode <= KEY_MAX) {
            uint32_t mods = wlr_keyboard_get_modifiers(kb);
            int action = lookup_action(d, kb, e->keycode, mods);
            if (action < 0 && (mods & WLR_MODIFIER_SHIFT))
                action = lookup_action(d, kb, e->keycode, mods & ~WLR_MODIFIER_SHIFT);
            k->super_alone = false;
            k->handled[e->keycode] = true;
            if (action == FG_ACT_LOCK) {
                fg_lock_session();
                return;
            }
            fg_wl_switcher_key(d, sym, action, mods & WLR_MODIFIER_SHIFT);
            return;
        }
        if (!pressed && e->keycode <= KEY_MAX && k->handled[e->keycode]) {
            k->handled[e->keycode] = false;
            return;
        }
        wlr_seat_keyboard_notify_key(d->seat, e->time_msec, e->keycode, e->state);
        return;
    }
    /* Shift stays with the focused app; two quick taps on their own also open the agent overlay. */
    if (fg_double_tap_key(&k->double_shift, sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R, pressed, e->time_msec) &&
        !shortcuts_inhibited(d) && !d->overview)
        fg_toggle_agent();
    if ((sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R) && !shortcuts_inhibited(d)) {
        /* Caps Lock or Num Lock being on must not stop a lone tap from opening the overview. */
        if (pressed)
            k->super_alone = (wlr_keyboard_get_modifiers(kb) &
                              (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)) == 0;
        else { if (k->super_alone) fg_wl_overview_toggle(d); k->super_alone = false; }
    } else if (pressed) {
        k->super_alone = false;
        int action = e->keycode <= KEY_MAX ? lookup_action(d, kb, e->keycode, wlr_keyboard_get_modifiers(kb)) : -1;
        /* Shift with the switcher's shortcut (Alt+Shift+Tab) opens it going backwards. */
        bool backwards = false;
        uint32_t held = wlr_keyboard_get_modifiers(kb);
        if (action < 0 && (held & WLR_MODIFIER_SHIFT) && e->keycode <= KEY_MAX) {
            int plain = lookup_action(d, kb, e->keycode, held & ~WLR_MODIFIER_SHIFT);
            if (plain == FG_ACT_SWITCH_WINDOWS || plain == FG_ACT_SWITCH_GROUP) {
                action = plain;
                backwards = true;
            }
        }
        if (action != FG_ACT_RESERVED && shortcuts_inhibited(d)) action = -1;
        if (action < 0 && sym == XKB_KEY_space && wlr_keyboard_get_modifiers(kb) == WLR_MODIFIER_LOGO &&
            keymap_layouts > 1 && !shortcuts_inhibited(d) && e->keycode <= KEY_MAX) {
            k->handled[e->keycode] = true;
            next_layout(d, kb);
            return;
        }
        /* Locking works everywhere, including the overview and its search. */
        if (action == FG_ACT_LOCK) {
            k->handled[e->keycode] = true;
            fg_lock_session();
            return;
        }
        /* Workspace shortcuts keep working while the overview and its search are open. */
        if (d->overview && fg_wl_overview_action(d, action)) {
            k->handled[e->keycode] = true;
            return;
        }
        if (d->overview && sym == XKB_KEY_F6 && d->keyboard_panel) {
            if (fg_wl_on_search(d, d->seat->keyboard_state.focused_surface))
                wlr_seat_keyboard_notify_clear_focus(d->seat);
            else fg_wl_enter(d, d->keyboard_panel->surface->surface);
            if (e->keycode <= KEY_MAX) k->handled[e->keycode] = true;
            return;
        }
        if (d->overview && fg_wl_on_search(d, d->seat->keyboard_state.focused_surface)) {
            if (!fg_wl_text_input_key(kb, e))
                wlr_seat_keyboard_notify_key(d->seat, e->time_msec, e->keycode, e->state);
            return;
        }
        if (d->overview) {
            if (e->keycode <= KEY_MAX) k->handled[e->keycode] = true;
            if (!fg_wl_overview_queue_text(d, kb, sym, e->keycode, e->time_msec))
                fg_wl_overview_key(d, sym, wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_SHIFT);
            return;
        }
        if ((action == FG_ACT_SWITCH_WINDOWS || action == FG_ACT_SWITCH_GROUP) && e->keycode <= KEY_MAX) {
            k->handled[e->keycode] = true;
            fg_wl_switcher_open(d, action == FG_ACT_SWITCH_GROUP, backwards, held);
            return;
        }
        if (e->keycode <= KEY_MAX && shortcut(d, action)) {
            k->handled[e->keycode] = true;
            return;
        }
    }
    if (!pressed && e->keycode <= KEY_MAX && k->handled[e->keycode]) {
        k->handled[e->keycode] = false;
        return;
    }
    if (!fg_wl_text_input_key(kb, e))
        wlr_seat_keyboard_notify_key(d->seat, e->time_msec, e->keycode, e->state);
}

static void modifiers(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *k = wl_container_of(listener, k, modifiers);
    struct Desktop *d = k->desktop;
    wlr_seat_set_keyboard(d->seat, k->keyboard);
    if (d->locked) {
        if (fg_wl_is_lock_surface(d, d->seat->keyboard_state.focused_surface))
            wlr_seat_keyboard_send_modifiers(d->seat, &k->keyboard->modifiers);
    } else if (!fg_wl_text_input_modifiers(k->keyboard))
        wlr_seat_keyboard_notify_modifiers(d->seat, &k->keyboard->modifiers);
    if (d->switcher) fg_wl_switcher_modifiers(d, wlr_keyboard_get_modifiers(k->keyboard));
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *k = wl_container_of(listener, k, destroy);
    struct Desktop *d = k->desktop;
    wl_list_remove(&k->link);
    wl_list_remove(&k->key.link);
    wl_list_remove(&k->modifiers.link);
    wl_list_remove(&k->destroy.link);
    if (wl_list_empty(&d->keyboards)) wlr_seat_set_capabilities(d->seat, WL_SEAT_CAPABILITY_POINTER);
    else {
        struct Keyboard *next = wl_container_of(d->keyboards.next, next, link);
        wlr_seat_set_keyboard(d->seat, next->keyboard);
    }
    free(k);
}

/* The lab's FIFO (gestures.c) drives the pointer across outputs, which the nested X11 backend's
 * per-output pointers cannot. */
void fg_wl_test_pointer(struct Desktop *d, double x, double y) {
    fg_wl_lock_activity(d);
    wlr_cursor_warp_closest(d->cursor, NULL, x, y);
    cursor_update(d, (uint32_t)(g_get_monotonic_time() / 1000));
    fg_wl_hot_corners_motion(d);
    wlr_seat_pointer_notify_frame(d->seat); /* clients such as dunst act on a pointer frame */
}

void fg_wl_test_button(struct Desktop *d, bool pressed) {
    struct wlr_pointer_button_event e = {.time_msec = (uint32_t)(g_get_monotonic_time() / 1000), .button = BTN_LEFT,
                                         .state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                                          : WL_POINTER_BUTTON_STATE_RELEASED};
    button(&d->button, &e);
    wlr_seat_pointer_notify_frame(d->seat);
}

static void new_input(struct wl_listener *listener, void *data);

/* The lab's FIFO types on a keyboard of its own ("key Alt_L down"), so a lab without one (the headless
 * backend) drives the same key path as a real keyboard. */
static const struct wlr_keyboard_impl test_keyboard_impl = {.name = "stillo-virtual-keyboard"};

static struct wlr_keyboard *virtual_keyboard(struct Desktop *d) {
    static struct wlr_keyboard *keyboard;
    if (!keyboard) {
        keyboard = calloc(1, sizeof(*keyboard));
        if (!keyboard) return NULL;
        wlr_keyboard_init(keyboard, &test_keyboard_impl, "stillo-virtual-keyboard");
        new_input(&d->input, &keyboard->base);
    }
    return keyboard->keymap ? keyboard : NULL;
}

static void virtual_code(struct wlr_keyboard *keyboard, xkb_keycode_t code, bool pressed) {
    struct wlr_keyboard_key_event e = {.time_msec = (uint32_t)(g_get_monotonic_time() / 1000),
                                       .keycode = code - 8, .update_state = true,
                                       .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED};
    wlr_keyboard_notify_key(keyboard, &e);
}

/* The keycode that gives sym on the first layout, on level 0 or 1 (Shift). */
static bool find_keysym(struct wlr_keyboard *keyboard, xkb_keysym_t sym, xkb_keycode_t *out, int *level) {
    xkb_keycode_t min = xkb_keymap_min_keycode(keyboard->keymap), max = xkb_keymap_max_keycode(keyboard->keymap);
    for (int l = 0; l <= 1; ++l)
        for (xkb_keycode_t code = min; code <= max; ++code) {
            const xkb_keysym_t *syms;
            int n = xkb_keymap_key_get_syms_by_level(keyboard->keymap, code, 0, (xkb_level_index_t)l, &syms);
            for (int i = 0; i < n; ++i)
                if (syms[i] == sym) {
                    *out = code;
                    *level = l;
                    return true;
                }
        }
    return false;
}

void fg_wl_test_key(struct Desktop *d, const char *name, bool pressed) {
    struct wlr_keyboard *keyboard = virtual_keyboard(d);
    xkb_keysym_t sym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
    xkb_keycode_t code;
    int level;
    if (!keyboard || sym == XKB_KEY_NoSymbol || !find_keysym(keyboard, sym, &code, &level) || level != 0) return;
    virtual_code(keyboard, code, pressed);
}

bool fg_wl_virtual_keysym(struct Desktop *d, uint32_t sym, bool pressed) {
    struct wlr_keyboard *keyboard = virtual_keyboard(d);
    xkb_keycode_t code, shift;
    int level, shift_level;
    if (!keyboard || !find_keysym(keyboard, sym, &code, &level)) return false;
    bool with_shift = level == 1 && find_keysym(keyboard, XKB_KEY_Shift_L, &shift, &shift_level);
    if (with_shift && pressed) virtual_code(keyboard, shift, true);
    virtual_code(keyboard, code, pressed);
    if (with_shift && !pressed) virtual_code(keyboard, shift, false);
    return true;
}

void fg_wl_virtual_button(struct Desktop *d, uint32_t code, bool pressed) {
    fg_wl_lock_activity(d);
    struct wlr_pointer_button_event e = {.time_msec = (uint32_t)(g_get_monotonic_time() / 1000), .button = code,
                                         .state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                                          : WL_POINTER_BUTTON_STATE_RELEASED};
    button(&d->button, &e);
    wlr_seat_pointer_notify_frame(d->seat);
}

static void new_input(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, input);
    struct wlr_input_device *dev = data;
    if (dev->type == WLR_INPUT_DEVICE_POINTER) {
        wlr_cursor_attach_input_device(d->cursor, dev);
        fg_wl_gestures_add_pointer(d, dev); /* trackpad and mouse preferences */
        /* A pointer tied to one output (each window of the nested X11 backend, or a tablet-like
         * device named by udev) reports absolute positions within that output only. */
        struct wlr_pointer *pointer = wlr_pointer_from_input_device(dev);
        struct Monitor *m;
        if (pointer->output_name) wl_list_for_each(m, &d->monitors, link) {
            if (strcmp(m->output->name, pointer->output_name) == 0) {
                wlr_cursor_map_input_to_output(d->cursor, dev, m->output);
                break;
            }
        }
    } else if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
        struct wlr_keyboard *kb = wlr_keyboard_from_input_device(dev);
        struct xkb_keymap *keymap = configured_keymap();
        if (!keymap) return;
        bool ok = wlr_keyboard_set_keymap(kb, keymap);
        xkb_keymap_unref(keymap);
        if (!ok) return;
        struct Keyboard *k = calloc(1, sizeof(*k));
        if (!k) return;
        k->desktop = d;
        k->keyboard = kb;
        wl_list_insert(&d->keyboards, &k->link);
        wlr_keyboard_set_repeat_info(kb, 30, 400);
        watch(&kb->events.key, &k->key, key);
        watch(&kb->events.modifiers, &k->modifiers, modifiers);
        watch(&dev->events.destroy, &k->destroy, keyboard_destroy);
        wlr_seat_set_keyboard(d->seat, kb);
    }
    wlr_seat_set_capabilities(d->seat, WL_SEAT_CAPABILITY_POINTER |
        (wl_list_empty(&d->keyboards) ? 0 : WL_SEAT_CAPABILITY_KEYBOARD));
}

void fg_wl_setup_input(struct Desktop *d) {
    watch(&d->backend->events.new_input, &d->input, new_input);
    watch(&d->cursor->events.motion, &d->motion, motion);
    watch(&d->cursor->events.motion_absolute, &d->absolute, absolute);
    watch(&d->cursor->events.button, &d->button, button);
    watch(&d->cursor->events.axis, &d->axis, axis);
    watch(&d->cursor->events.frame, &d->frame, frame);
    watch(&d->seat->events.request_set_cursor, &d->set_cursor, set_cursor);
    struct wlr_cursor_shape_manager_v1 *shapes = wlr_cursor_shape_manager_v1_create(d->display, 2);
    if (shapes) watch(&shapes->events.request_set_shape, &d->set_cursor_shape, set_cursor_shape);
    else wl_list_init(&d->set_cursor_shape.link);
    watch(&d->seat->events.request_set_selection, &d->set_selection, set_selection);
    watch(&d->seat->events.request_set_primary_selection, &d->set_primary_selection, set_primary_selection);
}

void fg_wl_shutdown_input(struct Desktop *d) {
    wl_list_remove(&d->input.link);
    wl_list_remove(&d->motion.link);
    wl_list_remove(&d->absolute.link);
    wl_list_remove(&d->button.link);
    wl_list_remove(&d->axis.link);
    wl_list_remove(&d->frame.link);
    wl_list_remove(&d->set_cursor.link);
    wl_list_remove(&d->set_cursor_shape.link);
    wl_list_remove(&d->set_selection.link);
    wl_list_remove(&d->set_primary_selection.link);
}
