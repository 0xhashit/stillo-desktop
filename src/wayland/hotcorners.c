/* Hot corners (Settings > Multitasking): resting the pointer in a corner of a display runs the action set for it.
 * A corner acts once, then waits until the pointer has left. It does nothing during a drag, over a fullscreen
 * window, or while a game holds the pointer. */
#include "internal.h"
#include "../core/hot-corners.h"
#include <glib.h>

static FgCorner corner = FG_CORNER_NONE; /* the one the pointer is in */
static FgRect display;                   /* the display it belongs to */
static bool spent;                       /* it acted, or was passed over, for this visit */
static struct wl_event_source *timer;

static bool blocked(struct Desktop *d, int action) {
    if (d->locked || d->switcher || d->drag || d->constraint || d->seat->pointer_state.button_count) return true;
    if (d->overview) return action != FG_ACT_OVERVIEW && action != FG_ACT_LOCK;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (!fg_wl_shown(w) || !fg_wl_on_workspace(w) || !(w->xdg ? w->xdg->current.fullscreen : w->x11->fullscreen))
            continue;
        FgRect r = fg_wl_geometry(w);
        if (r.x < display.x + display.width && r.x + r.width > display.x && r.y < display.y + display.height &&
            r.y + r.height > display.y) return true;
    }
    return false;
}

static void act(struct Desktop *d) {
    spent = true;
    int action = fg_corner_action(corner);
    if (action >= 0 && !blocked(d, action)) fg_wl_run_action(d, action);
}

static int rested(void *data) {
    if (corner != FG_CORNER_NONE && !spent) act(data);
    return 0;
}

void fg_wl_hot_corners_motion(struct Desktop *d) {
    double x = d->cursor->x, y = d->cursor->y;
    if (corner != FG_CORNER_NONE) {
        if (spent && !fg_corner_left(display, corner, x, y)) return;
    }
    FgRect outputs[16];
    int count = fg_wl_output_boxes(d, outputs, 16), at = 0;
    FgCorner now = fg_corner_at(outputs, count, x, y, &at);
    if (now != FG_CORNER_NONE && now == corner && !spent) return; /* still waiting there */
    if (timer) wl_event_source_timer_update(timer, 0);
    corner = now;
    spent = false;
    if (now == FG_CORNER_NONE) return;
    display = outputs[at];
    int action = fg_corner_action(now);
    if (action < 0 || blocked(d, action)) {
        spent = true;
        return;
    }
    int delay = fg_corner_delay();
    if (delay > 0 && !timer) timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), rested, d);
    if (delay > 0 && timer) wl_event_source_timer_update(timer, delay);
    else act(d);
}
