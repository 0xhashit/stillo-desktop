/* Show desktop: every window on the current workspace, or only those on the pointer's display, slides off to the
 * side so the wallpaper and its widgets can be seen and used, and the same shortcut or hot corner brings them
 * back. A window that is aside keeps its place (fg_wl_geometry), zone and stacking; only its scene node is off.
 * During the slide the node is drawn (slide_x, slide_y) away from that place, so title bars, borders and live
 * contents move with it. */
#include "motion.h"
#include "../core/hot-corners.h"
#include <glib.h>
#include <math.h>

enum { OUTPUTS_MAX = 16 };

static struct Window *had_focus; /* gets the keyboard again when it comes back */

bool fg_wl_shown(struct Window *w) {
    return w->mapped && !w->minimized && !w->aside;
}

int fg_wl_output_boxes(struct Desktop *d, FgRect *out, int max) {
    int n = 0;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        if (n == max) break;
        struct wlr_box box;
        wlr_output_layout_get_box(d->layout, lo->output, &box);
        out[n++] = (FgRect){box.x, box.y, box.width, box.height};
    }
    return n;
}

/* The display at a point, or the nearest one. */
static int index_at(const FgRect *outputs, int count, double x, double y) {
    int best = -1;
    double closest = 0;
    for (int i = 0; i < count; ++i) {
        FgRect o = outputs[i];
        double dx = x < o.x ? o.x - x : x >= o.x + o.width ? x - (o.x + o.width) + 1 : 0;
        double dy = y < o.y ? o.y - y : y >= o.y + o.height ? y - (o.y + o.height) + 1 : 0;
        if (best < 0 || dx * dx + dy * dy < closest) {
            best = i;
            closest = dx * dx + dy * dy;
        }
    }
    return best;
}

static int index_of(struct Window *w, const FgRect *outputs, int count) {
    FgRect r = fg_wl_geometry(w);
    return index_at(outputs, count, r.x + r.width / 2., r.y + r.height / 2.);
}

static bool takes_part(struct Window *w) {
    return w->mapped && !w->minimized && !(w->x11 && w->x11->override_redirect) && fg_wl_on_workspace(w);
}

static void shift(struct Window *w, int x, int y) {
    struct wlr_scene_node *node = &w->tree->node;
    int home_x = node->x - w->slide_x, home_y = node->y - w->slide_y;
    w->slide_x = x;
    w->slide_y = y;
    wlr_scene_node_set_position(node, home_x + x, home_y + y);
}

/* Ends a slide where it was going. */
void fg_wl_aside_settle(struct Window *w) {
    if (!w->sliding) return;
    w->sliding = false;
    shift(w, 0, 0);
    wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
}

static void slide(struct Window *w, bool aside, bool animate, const FgRect *outputs, int count) {
    struct Desktop *d = w->desktop;
    int i = index_of(w, outputs, count), dx = 0, dy = 0;
    int from_x = w->slide_x, from_y = w->slide_y;
    bool turning = w->sliding;
    fg_wl_motion_cancel(w); /* also puts the node back in its place */
    w->aside = aside;
    bool moves = animate && fg_motion_enabled() && !d->locked && !d->overview && i >= 0 &&
                 fg_aside_offset(fg_wl_geometry(w), outputs[i], outputs, count, &dx, &dy);
    if (!moves) {
        wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
        return;
    }
    if (!turning) {
        from_x = aside ? 0 : dx;
        from_y = aside ? 0 : dy;
    }
    w->sliding = true;
    w->slide_from_x = from_x;
    w->slide_from_y = from_y;
    w->slide_to_x = aside ? dx : 0;
    w->slide_to_y = aside ? dy : 0;
    w->slide_start = g_get_monotonic_time();
    shift(w, from_x, from_y);
    wlr_scene_node_set_enabled(&w->tree->node, true);
}

bool fg_wl_aside_frame(struct Desktop *d, int64_t now) {
    bool active = false, ended = false;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (!w->sliding) continue;
        int64_t ms = (now - w->slide_start) / 1000;
        if (ms >= FG_ASIDE_MS) {
            fg_wl_aside_settle(w);
            ended = true;
            continue;
        }
        double t = fg_aside_progress(ms);
        shift(w, (int)lround(w->slide_from_x + (w->slide_to_x - w->slide_from_x) * t),
              (int)lround(w->slide_from_y + (w->slide_to_y - w->slide_from_y) * t));
        active = true;
    }
    if (ended && !active) fg_wl_pointer_refresh(d); /* a widget or window is under the still pointer now */
    return active;
}

static void bring_back(struct Desktop *d, int only, bool animate, bool refocus) {
    FgRect outputs[OUTPUTS_MAX];
    int count = fg_wl_output_boxes(d, outputs, OUTPUTS_MAX);
    bool any = false;
    struct Window *w, *back = NULL;
    wl_list_for_each(w, &d->views, link) {
        if (!w->aside || (only >= 0 && (!fg_wl_on_workspace(w) || index_of(w, outputs, count) != only))) continue;
        slide(w, false, animate, outputs, count);
        if (w == had_focus) back = w;
        any = true;
    }
    if (!any) return;
    if (back) had_focus = NULL;
    if (refocus && !d->locked) {
        if (back && fg_wl_on_workspace(back)) fg_wl_focus(d, back);
        else if (!d->focused) fg_wl_refocus(d);
    }
    fg_wl_request_frames(d);
}

void fg_wl_aside_return_all(struct Desktop *d) {
    bring_back(d, -1, false, true);
}

void fg_wl_aside_return(struct Window *w) {
    FgRect outputs[OUTPUTS_MAX];
    int count = fg_wl_output_boxes(w->desktop, outputs, OUTPUTS_MAX);
    if (fg_wl_on_workspace(w)) bring_back(w->desktop, index_of(w, outputs, count), true, false);
    if (!w->aside) return;
    w->aside = false;
    wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
}

void fg_wl_aside_forget(struct Window *w) {
    if (had_focus == w) had_focus = NULL;
    fg_wl_aside_settle(w);
    w->aside = false;
}

void fg_wl_aside_toggle(struct Desktop *d, bool one_display) {
    if (d->locked || d->overview) return;
    FgRect outputs[OUTPUTS_MAX];
    int count = fg_wl_output_boxes(d, outputs, OUTPUTS_MAX);
    if (!count) return;
    int only = one_display ? index_at(outputs, count, d->cursor->x, d->cursor->y) : -1;
    int shown[OUTPUTS_MAX] = {0}, aside[OUTPUTS_MAX] = {0};
    struct Window *w;
    wl_list_for_each(w, &d->views, link)
        if (takes_part(w)) ++(w->aside ? aside : shown)[index_of(w, outputs, count)];
    if (!fg_aside_hides(shown, aside, count, only)) {
        bring_back(d, only, true, true);
        return;
    }
    fg_wl_gestures_cancel(d);
    d->drag = NULL;
    fg_wl_snap_preview(d, FG_ZONE_NONE, 0, 0, NULL);
    wl_list_for_each(w, &d->views, link) {
        int i = takes_part(w) && !w->aside ? index_of(w, outputs, count) : -1;
        /* A display that is already clear keeps what was opened there since. */
        if (i < 0 || aside[i] || (only >= 0 && i != only)) continue;
        struct wlr_xdg_popup *popup, *next;
        if (w->xdg) wl_list_for_each_safe(popup, next, &w->xdg->base->popups, link) wlr_xdg_popup_destroy(popup);
        slide(w, true, true, outputs, count);
    }
    struct wlr_surface *pointer = d->seat->pointer_state.focused_surface;
    struct Window *under = pointer ? fg_wl_window_for_surface(d, pointer) : NULL;
    if (under && under->aside) wlr_seat_pointer_notify_clear_focus(d->seat);
    if (d->focused && d->focused->aside) {
        struct Window *left = d->focused;
        had_focus = left;
        d->focused = NULL; /* first, so the published state drops "activated" (workspaces.c) */
        fg_wl_activate(left, false);
        fg_wl_refocus(d);
    }
    if (!fg_motion_enabled()) fg_wl_pointer_refresh(d);
    fg_wl_request_frames(d);
}
