#include "motion.h"
#include <gio/gio.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/util/log.h>

struct LockSurface {
    struct Desktop *desktop;
    struct wlr_session_lock_surface_v1 *surface;
    struct wlr_scene_tree *tree;
    struct wl_list link;
    struct wl_listener map, destroy;
    int width, height;
};

/* Repaint a whole output on its next frame. wlroots 0.18+ skips a frame without damage, so mark
 * the output as needing one as well; the scene then renders the fully damaged ring. */
void fg_wl_damage_whole(struct Monitor *m) {
    wlr_damage_ring_add_whole(&m->scene->damage_ring);
    wlr_output_update_needs_frame(m->output);
    wlr_output_schedule_frame(m->output);
}

bool fg_wl_is_lock_surface(struct Desktop *d, struct wlr_surface *s) {
    if (!s || !d->lock)
        return false;
    s = wlr_surface_get_root_surface(s);
    struct LockSurface *ls;
    wl_list_for_each(ls, &d->lock_surfaces,
                     link) if (ls->surface->surface == s && s->mapped) return true;
    return false;
}

static void lock_ready(struct Desktop *d) {
    if (!d->lock || d->lock_sent)
        return;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) if (m->output->enabled && !m->lock_presented) return;
    d->lock_sent = true;
    wlr_session_lock_v1_send_locked(d->lock);
}

void fg_wl_lock_present(struct wl_listener *listener, void *data) {
    struct Monitor *m = wl_container_of(listener, m, present);
    struct wlr_output_event_present *event = data;
    if (!m->desktop->locked || !m->lock_frame_queued || (int32_t)(event->commit_seq - m->lock_frame_seq) < 0)
        return;
    m->lock_frame_queued = false;
    if (event->presented) {
        m->lock_presented = true;
        lock_ready(m->desktop);
    } else {
        fg_wl_damage_whole(m);
    }
}

static void position(struct LockSurface *ls) {
    struct wlr_box b;
    wlr_output_layout_get_box(ls->desktop->layout, ls->surface->output, &b);
    if (b.width <= 0 || b.height <= 0)
        return;
    wlr_scene_node_set_position(&ls->tree->node, b.x, b.y);
    if (b.width != ls->width || b.height != ls->height) {
        ls->width = b.width;
        ls->height = b.height;
        wlr_session_lock_surface_v1_configure(ls->surface, b.width, b.height);
    }
}

void fg_wl_lock_arrange(struct Desktop *d) {
    if (!d->locked)
        return;
    struct LockSurface *ls;
    wl_list_for_each(ls, &d->lock_surfaces, link) position(ls);
    lock_ready(d);
}

static void lock_map(struct wl_listener *listener, void *unused) {
    (void)unused;
    struct LockSurface *ls = wl_container_of(listener, ls, map);
    fg_wl_enter(ls->desktop, ls->surface->surface);
}

static void lock_surface_destroy(struct wl_listener *listener, void *unused) {
    (void)unused;
    struct LockSurface *ls = wl_container_of(listener, ls, destroy);
    struct Desktop *d = ls->desktop;
    wl_list_remove(&ls->link);
    wl_list_remove(&ls->map.link);
    wl_list_remove(&ls->destroy.link);
    wlr_scene_node_destroy(&ls->tree->node);
    free(ls);
    wl_list_for_each(ls, &d->lock_surfaces, link) {
        if (ls->surface->surface->mapped) {
            fg_wl_enter(d, ls->surface->surface);
            break;
        }
    }
}

static void new_surface(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, lock_surface);
    struct wlr_session_lock_surface_v1 *s = data;
    struct LockSurface *ls = calloc(1, sizeof(*ls));
    if (!ls) {
        wl_client_post_no_memory(wl_resource_get_client(s->resource));
        return;
    }
    ls->desktop = d;
    ls->surface = s;
    ls->tree = wlr_scene_tree_create(d->lock_tree);
    if (!ls->tree || !wlr_scene_subsurface_tree_create(ls->tree, s->surface)) {
        if (ls->tree)
            wlr_scene_node_destroy(&ls->tree->node);
        free(ls);
        wl_client_post_no_memory(wl_resource_get_client(s->resource));
        return;
    }
    wl_list_insert(&d->lock_surfaces, &ls->link);
    watch(&s->surface->events.map, &ls->map, lock_map);
    watch(&s->events.destroy, &ls->destroy, lock_surface_destroy);
    position(ls);
}

static void light_up(struct Desktop *d);
static void arm_dark(struct Desktop *d);
static int display_off_after(void);

static void unlock(struct wl_listener *listener, void *unused) {
    (void)unused;
    struct Desktop *d = wl_container_of(listener, d, unlock);
    if (!d->lock || !d->lock_sent)
        return;
    d->locked = false;
    light_up(d);
    if (d->dark_timer)
        wl_event_source_timer_update(d->dark_timer, 0);
    wlr_scene_node_set_enabled(&d->lock_tree->node, false);
    wlr_scene_node_set_enabled(&d->normal_tree->node, true);
    fg_wl_refocus(d);
}

/* ---- displays off while locked ---- */

/* org.stillo.desktop lock-display-off, read at each lock so a change in Settings applies next time. */
static int display_off_after(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "lock-display-off"))
        return 0;
    g_autoptr(GSettings) settings = g_settings_new_full(schema, NULL, NULL);
    return MAX(g_settings_get_int(settings, "lock-display-off"), 0);
}

/* Turning a display off is a plain disable, as on exit: the cleanest state for NVIDIA's driver. The layout
 * keeps its place, and changing_outputs keeps windows where they are and the display list unchanged. */
static int go_dark(void *data) {
    struct Desktop *d = data;
    if (!d->locked || d->dark)
        return 0;
    d->changing_outputs = true;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) {
        if (!m->output->enabled)
            continue;
        m->dark_mode = m->output->current_mode;
        m->dark_width = m->output->width;
        m->dark_height = m->output->height;
        m->dark_refresh = m->output->refresh;
        struct wlr_output_state off;
        wlr_output_state_init(&off);
        wlr_output_state_set_enabled(&off, false);
        if (wlr_output_commit_state(m->output, &off)) {
            m->lock_dark = true;
            wlr_log(WLR_INFO, "Turned %s off while locked", m->output->name);
        } else {
            wlr_log(WLR_ERROR, "Could not turn %s off while locked", m->output->name);
        }
        wlr_output_state_finish(&off);
    }
    d->changing_outputs = false;
    d->dark = true;
    return 0;
}

static void light_up(struct Desktop *d) {
    if (!d->dark)
        return;
    d->dark = false;
    d->changing_outputs = true;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) {
        if (!m->lock_dark)
            continue;
        m->lock_dark = false;
        struct wlr_output_state on;
        wlr_output_state_init(&on);
        wlr_output_state_set_enabled(&on, true);
        if (m->dark_mode)
            wlr_output_state_set_mode(&on, m->dark_mode);
        else if (m->dark_width > 0 && m->dark_height > 0)
            wlr_output_state_set_custom_mode(&on, m->dark_width, m->dark_height, m->dark_refresh);
        if (!wlr_output_commit_state(m->output, &on))
            wlr_log(WLR_ERROR, "Could not turn %s back on", m->output->name);
        wlr_output_state_finish(&on);
        m->lock_presented = false;
        m->lock_frame_queued = false;
        fg_wl_damage_whole(m);
    }
    d->changing_outputs = false;
}

static void arm_dark(struct Desktop *d) {
    if (d->dark_after <= 0) {
        if (d->dark_timer)
            wl_event_source_timer_update(d->dark_timer, 0);
        return;
    }
    if (!d->dark_timer)
        d->dark_timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), go_dark, d);
    if (d->dark_timer)
        wl_event_source_timer_update(d->dark_timer, d->dark_after * 1000);
}

bool fg_wl_lock_activity(struct Desktop *d) {
    if (!d->locked)
        return false;
    bool woke = d->dark;
    light_up(d);
    arm_dark(d);
    return woke;
}

/* stillo-lock's supervisor normally restarts a crashed locker within a moment. If the whole locker is gone,
 * start a new one, and keep trying while the session stays locked without one. */
static int relock(void *data) {
    struct Desktop *d = data;
    if (d->locked && !d->lock) {
        wlr_log(WLR_ERROR, "The session is locked without a locker; starting one");
        fg_lock_session();
        wl_event_source_timer_update(d->relock_timer, 5000);
    }
    return 0;
}

static void relock_later(struct Desktop *d) {
    if (!d->relock_timer)
        d->relock_timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), relock, d);
    if (d->relock_timer)
        wl_event_source_timer_update(d->relock_timer, 3000);
}

static void lock_destroy(struct wl_listener *listener, void *unused) {
    (void)unused;
    struct Desktop *d = wl_container_of(listener, d, lock_destroy);
    wl_list_remove(&d->lock_surface.link);
    wl_list_remove(&d->unlock.link);
    wl_list_remove(&d->lock_destroy.link);
    d->lock = NULL;
    d->lock_sent = false;
    if (d->locked) {
        // The authorized locker vanished. Keep normal clients hidden and unfocused, and accept a new locker.
        wlr_seat_keyboard_clear_focus(d->seat);
        wlr_seat_pointer_clear_focus(d->seat);
        relock_later(d);
    }
}

static void new_lock(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, new_lock);
    struct wlr_session_lock_v1 *lock = data;
    /* One locker at a time. A session left locked by a locker that died takes a new one, as
     * ext-session-lock-v1 allows. */
    if (d->lock) {
        wlr_session_lock_v1_destroy(lock);
        return;
    }
    if (d->relock_timer)
        wl_event_source_timer_update(d->relock_timer, 0);
    fg_wl_switcher_cancel(d);
    bool was_locked = d->locked;
    d->locked = true;
    fg_wl_activation_clear(d);
    d->lock = lock;
    if (!was_locked) {
        d->dark_after = display_off_after();
        arm_dark(d);
    }
    fg_wl_motion_cancel_all(d);
    fg_wl_overview_end(d, NULL);
    d->drag = NULL;
    d->swallowed_button = 0;
    d->keyboard_panel = NULL;
    wlr_seat_keyboard_end_grab(d->seat);
    wlr_seat_pointer_end_grab(d->seat);
    wlr_seat_keyboard_clear_focus(d->seat);
    wlr_seat_pointer_clear_focus(d->seat);
    wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
    wlr_scene_node_set_enabled(&d->normal_tree->node, false);
    wlr_scene_node_set_enabled(&d->lock_tree->node, true);
    watch(&lock->events.new_surface, &d->lock_surface, new_surface);
    watch(&lock->events.unlock, &d->unlock, unlock);
    watch(&lock->events.destroy, &d->lock_destroy, lock_destroy);
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) {
        m->lock_presented = false;
        m->lock_frame_queued = false;
        fg_wl_damage_whole(m);
    }
    lock_ready(d);
}

void fg_wl_lock_init(struct Desktop *d) {
    wl_list_init(&d->lock_surfaces);
    wlr_scene_node_set_enabled(&d->lock_tree->node, false);
    struct wlr_session_lock_manager_v1 *manager = wlr_session_lock_manager_v1_create(d->display);
    if (manager)
        watch(&manager->events.new_lock, &d->new_lock, new_lock);
}
