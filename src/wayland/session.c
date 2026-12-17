// Saving and restoring the session on Wayland: a snapshot of the toplevels every two seconds, and the saved
// workspace, place and state for windows of apps relaunched at login.
#include "internal.h"
#include <glib.h>
#include <xcb/xcb_icccm.h>

static bool transient(struct Window *w) {
    return w->xdg ? w->xdg->parent != NULL : w->x11->parent != NULL;
}

static const char *app_of(struct Window *w) {
    return w->xdg ? w->xdg->app_id : w->x11->class;
}

static pid_t pid_of(struct Window *w) {
    if (w->x11)
        return w->x11->pid;
    pid_t pid = 0;
    struct wl_client *client = wl_resource_get_client(w->xdg->base->resource);
    if (client)
        wl_client_get_credentials(client, &pid, NULL, NULL);
    return pid;
}

static int snapshot(void *data) {
    struct Desktop *d = data;
    FgSession *session = fg_session_new();
    struct Window *w;
    wl_list_for_each_reverse(w, &d->views, link) {
        if (!w->mapped || (w->x11 && w->x11->override_redirect) || transient(w))
            continue;
        bool fullscreen = w->xdg ? w->xdg->current.fullscreen : w->x11->fullscreen;
        FgPlacement place = fullscreen ? FG_PLACE_FULLSCREEN
                          : w->fixed && w->zone == FG_ZONE_MAXIMIZE ? FG_PLACE_MAXIMIZED
                          : w->fixed && w->zone != FG_ZONE_NONE ? FG_PLACE_ZONE : FG_PLACE_FLOATING;
        FgRect now = fg_wl_geometry(w);
        FgRect box = w->fixed || fullscreen ? w->restore : now;
        if (box.width <= 0 || box.height <= 0)
            box = now;
        FgRect output = fg_wl_area(d, now.x + now.width / 2., now.y + now.height / 2., false);
        fg_session_add(session, app_of(w), pid_of(w), w->workspace, output, box, place, w->zone, w->minimized);
    }
    fg_session_save(session);
    fg_session_free(session);
    wl_event_source_timer_update(d->session_timer, 2000);
    return 0;
}

void fg_wl_session_start(struct Desktop *d) {
    d->restore = fg_session_restore_start();
    d->session_timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), snapshot, d);
    if (d->session_timer)
        wl_event_source_timer_update(d->session_timer, 2000);
}

void fg_wl_session_stop(struct Desktop *d) {
    if (d->session_timer)
        wl_event_source_remove(d->session_timer);
    d->session_timer = NULL;
    fg_session_flush();
    fg_session_free(d->restore);
    d->restore = NULL;
}

static int outputs(struct Desktop *d, FgRect *boxes, int capacity) {
    int count = 0;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        if (count == capacity)
            break;
        struct wlr_box b;
        wlr_output_layout_get_box(d->layout, lo->output, &b);
        if (!wlr_box_empty(&b))
            boxes[count++] = (FgRect){b.x, b.y, b.width, b.height};
    }
    return count;
}

const FgSavedWindow *fg_wl_session_claim(struct Window *w) {
    struct Desktop *d = w->desktop;
    if (!d->restore || (w->x11 && w->x11->override_redirect) || transient(w))
        return NULL;
    const FgSavedWindow *saved = fg_session_claim(d->restore, app_of(w), pid_of(w));
    if (saved)
        w->workspace = fg_workspace_clamp(&d->ws, saved->workspace);
    return saved;
}

void fg_wl_session_forget(struct Window *w) {
    if (!w->settle)
        return;
    wl_list_remove(&w->settle_commit.link);
    w->settle = 0;
}

static bool fixed_size(struct Window *w) {
    if (w->xdg) {
        struct wlr_xdg_toplevel_state *s = &w->xdg->current;
        return s->min_width > 0 && s->min_width == s->max_width && s->min_height > 0 && s->min_height == s->max_height;
    }
    xcb_size_hints_t *h = w->x11->size_hints;
    return h && h->min_width > 0 && h->min_width == h->max_width && h->min_height > 0 && h->min_height == h->max_height;
}

static void offer(struct Window *w) {
    if (w->xdg)
        w->settle_serial = wlr_xdg_toplevel_set_size(w->xdg, w->wanted.width, MAX(1, w->wanted.height - w->bar));
    else
        wlr_xwayland_surface_configure(w->x11, w->wanted.x, w->wanted.y + w->bar, w->wanted.width,
                                       MAX(1, w->wanted.height - w->bar)); /* wanted is the frame, title bar included */
}

/* Apps often pick their own size in their first frames (a remembered or natural size) and so ignore the size
 * offered when they map. Offer the saved box again once the client has answered, a few times at most. */
static void settle(struct wl_listener *listener, void *data) {
    (void)data;
    struct Window *w = wl_container_of(listener, w, settle_commit);
    if (w->xdg && w->xdg->base->current.configure_serial < w->settle_serial)
        return; /* still drawing at the size it chose before our offer */
    FgRect now = fg_wl_geometry(w);
    if (w->fixed || fixed_size(w) || (now.width == w->wanted.width && now.height == w->wanted.height)) {
        fg_wl_session_forget(w);
        return;
    }
    if (--w->settle == 0) {
        wl_list_remove(&w->settle_commit.link);
        return;
    }
    offer(w);
}

void fg_wl_session_place(struct Window *w, const FgSavedWindow *saved) {
    FgRect boxes[16];
    int count = outputs(w->desktop, boxes, 16);
    FgRect box = fg_session_fit(saved, boxes, count, NULL);
    fg_wl_place(w, box);
    if (saved->placement == FG_PLACE_FLOATING && !fixed_size(w)) {
        fg_wl_session_forget(w);
        w->wanted = box;
        w->settle = 4;
        w->settle_serial = w->xdg ? w->xdg->base->scheduled_serial : 0;
        w->settle_commit.notify = settle;
        wl_signal_add(&fg_wl_surface(w)->events.commit, &w->settle_commit);
    }
    double cx = box.x + box.width / 2., cy = box.y + box.height / 2.;
    if (saved->placement == FG_PLACE_ZONE || saved->placement == FG_PLACE_MAXIMIZED ||
        saved->placement == FG_PLACE_FULLSCREEN) {
        fg_wl_snap(w, saved->placement == FG_PLACE_ZONE ? saved->zone : FG_ZONE_MAXIMIZE, cx, cy);
        w->restore = box; /* the client has not committed the saved size yet */
    }
    if (saved->minimized)
        fg_wl_minimize(w, true, false);
}
