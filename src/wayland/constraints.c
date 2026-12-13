/* Pointer input for games and 3D apps: relative-pointer-unstable-v1 gives the focused client raw, unaccelerated
 * motion that keeps coming at the screen edge, and pointer-constraints-unstable-v1 lets it lock the pointer in
 * place (mouse look) or confine it to its window (strategy games, RTS edge scrolling). Xwayland uses both for
 * X11 games that grab the pointer or warp it back to the centre, so Steam/Proton games get them too.
 *
 * A constraint is only active while its surface has both pointer and keyboard focus, and never while the
 * overview, Alt+Tab, the lock screen or a window move is in charge of the pointer, so Super, Alt+Tab and
 * clicking another window always get the pointer back. */
#include "internal.h"
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>

struct Constraint {
    struct Desktop *desktop;
    struct wlr_pointer_constraint_v1 *constraint;
    struct wl_listener set_region, destroy;
};

/* Layout position of the pointer-focused surface's origin. */
static void surface_origin(struct Desktop *d, double *x, double *y) {
    double sx = d->motion_owed ? d->owed_sx : d->seat->pointer_state.sx;
    double sy = d->motion_owed ? d->owed_sy : d->seat->pointer_state.sy;
    *x = d->cursor->x - sx;
    *y = d->cursor->y - sy;
}

static bool pointer_in_region(struct Desktop *d, struct wlr_pointer_constraint_v1 *c) {
    double ox, oy;
    surface_origin(d, &ox, &oy);
    if (!pixman_region32_not_empty(&c->region)) return true;
    return pixman_region32_contains_point(&c->region, (int)floor(d->cursor->x - ox), (int)floor(d->cursor->y - oy),
                                          NULL);
}

/* A confined pointer that is outside its region (the region shrank, or the window moved) goes to the nearest
 * point inside it, here the centre of its first rectangle. */
static void warp_into_region(struct Desktop *d, struct wlr_pointer_constraint_v1 *c) {
    if (c->type != WLR_POINTER_CONSTRAINT_V1_CONFINED || pointer_in_region(d, c)) return;
    int n = 0;
    pixman_box32_t *boxes = pixman_region32_rectangles(&c->region, &n);
    if (n <= 0) return;
    double ox, oy;
    surface_origin(d, &ox, &oy);
    double x = ox + (boxes[0].x1 + boxes[0].x2) / 2.0, y = oy + (boxes[0].y1 + boxes[0].y2) / 2.0;
    wlr_cursor_warp_closest(d->cursor, NULL, x, y);
    wlr_seat_pointer_warp(d->seat, x - ox, y - oy);
}

/* A locked pointer may say where the app drew its own pointer meanwhile; the real one reappears there. */
static void warp_to_hint(struct Desktop *d, struct wlr_pointer_constraint_v1 *c) {
    /* The pointer hidden while locked comes back; the client sets its own image again when it wants another. */
    if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
    if (c->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !c->current.cursor_hint.enabled ||
        c->surface != d->seat->pointer_state.focused_surface) return;
    double ox, oy;
    surface_origin(d, &ox, &oy);
    wlr_cursor_warp_closest(d->cursor, NULL, ox + c->current.cursor_hint.x, oy + c->current.cursor_hint.y);
    wlr_seat_pointer_warp(d->seat, c->current.cursor_hint.x, c->current.cursor_hint.y);
}

static void deactivate(struct Desktop *d) {
    struct wlr_pointer_constraint_v1 *c = d->constraint;
    if (!c) return;
    d->constraint = NULL;
    wlr_log(WLR_INFO, "Pointer constraint released");
    warp_to_hint(d, c);
    wlr_pointer_constraint_v1_send_deactivated(c); /* a oneshot constraint is destroyed here */
}

static bool constraints_allowed(struct Desktop *d) {
    return !d->overview && !d->locked && !d->switcher && !d->drag;
}

void fg_wl_constraint_update(struct Desktop *d) {
    if (!d->pointer_constraints) return;
    struct wlr_surface *surface = d->seat->pointer_state.focused_surface;
    struct wlr_pointer_constraint_v1 *want = NULL;
    if (surface && surface == d->seat->keyboard_state.focused_surface && constraints_allowed(d))
        want = wlr_pointer_constraints_v1_constraint_for_surface(d->pointer_constraints, surface, d->seat);
    if (want == d->constraint) return;
    /* A new constraint starts only once the pointer is inside its region (the protocol's rule). */
    if (want && !d->constraint && !pointer_in_region(d, want)) want = NULL;
    if (want == d->constraint) return;
    deactivate(d);
    if (!want) return;
    d->constraint = want;
    wlr_log(WLR_INFO, "Pointer %s for a client", want->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ? "locked" : "confined");
    /* A locked pointer is frozen and hidden; the game draws its own crosshair. */
    if (want->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) wlr_cursor_unset_image(d->cursor);
    wlr_pointer_constraint_v1_send_activated(want);
}

bool fg_wl_constrain_motion(struct Desktop *d, uint32_t time_msec, double rel_dx, double rel_dy,
                            double unaccel_dx, double unaccel_dy, double *dx, double *dy, double *ox, double *oy) {
    if (d->relative_pointer && (rel_dx != 0 || rel_dy != 0 || unaccel_dx != 0 || unaccel_dy != 0))
        wlr_relative_pointer_manager_v1_send_relative_motion(d->relative_pointer, d->seat,
            (uint64_t)time_msec * 1000, rel_dx, rel_dy, unaccel_dx, unaccel_dy);
    if (d->constraint && !constraints_allowed(d)) deactivate(d);
    struct wlr_pointer_constraint_v1 *c = d->constraint;
    if (!c) return false;
    surface_origin(d, ox, oy);
    if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
        *dx = *dy = 0;
        return true;
    }
    double sx = d->cursor->x - *ox, sy = d->cursor->y - *oy, nx, ny;
    if (wlr_region_confine(&c->region, sx, sy, sx + *dx, sy + *dy, &nx, &ny)) {
        *dx = nx - sx;
        *dy = ny - sy;
    }
    return true;
}

static void constraint_set_region(struct wl_listener *listener, void *data) {
    (void)data;
    struct Constraint *k = wl_container_of(listener, k, set_region);
    if (k->desktop->constraint == k->constraint) warp_into_region(k->desktop, k->constraint);
}

static void constraint_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Constraint *k = wl_container_of(listener, k, destroy);
    struct Desktop *d = k->desktop;
    if (d->constraint == k->constraint) {
        d->constraint = NULL;
        warp_to_hint(d, k->constraint);
    }
    wl_list_remove(&k->set_region.link);
    wl_list_remove(&k->destroy.link);
    free(k);
}

static void new_constraint(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, new_constraint);
    struct wlr_pointer_constraint_v1 *c = data;
    struct Constraint *k = calloc(1, sizeof *k);
    if (!k) return;
    k->desktop = d;
    k->constraint = c;
    watch(&c->events.set_region, &k->set_region, constraint_set_region);
    watch(&c->events.destroy, &k->destroy, constraint_destroy);
    fg_wl_constraint_update(d);
}

static void focus_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, constraint_pointer_focus);
    fg_wl_constraint_update(d);
}

static void keyboard_focus_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, constraint_keyboard_focus);
    fg_wl_constraint_update(d);
}

/* Must run before Xwayland starts, which looks for both globals once at startup. */
void fg_wl_constraints_init(struct Desktop *d) {
    d->relative_pointer = wlr_relative_pointer_manager_v1_create(d->display);
    d->pointer_constraints = wlr_pointer_constraints_v1_create(d->display);
    if (!d->pointer_constraints) return;
    watch(&d->pointer_constraints->events.new_constraint, &d->new_constraint, new_constraint);
    watch(&d->seat->pointer_state.events.focus_change, &d->constraint_pointer_focus, focus_changed);
    watch(&d->seat->keyboard_state.events.focus_change, &d->constraint_keyboard_focus, keyboard_focus_changed);
}

/* After the clients are gone (their constraints went with them), before the display is destroyed. */
void fg_wl_constraints_finish(struct Desktop *d) {
    if (!d->pointer_constraints) return;
    d->constraint = NULL;
    wl_list_remove(&d->new_constraint.link);
    wl_list_remove(&d->constraint_pointer_focus.link);
    wl_list_remove(&d->constraint_keyboard_focus.link);
}
