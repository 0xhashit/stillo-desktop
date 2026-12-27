#define _POSIX_C_SOURCE 200809L
#include <wayland-version.h>
#include "motion.h"
#include <glib.h>
#include <pthread.h>
#include <signal.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/session.h>
#include <wlr/backend/x11.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>

static struct wlr_output *output_at(struct Desktop *d, double x, double y) {
    struct wlr_output *out = wlr_output_layout_output_at(d->layout, x, y);
    return out ? out : wlr_output_layout_get_center_output(d->layout);
}

FgRect fg_wl_area(struct Desktop *d, double x, double y, bool usable) {
    struct wlr_output *out = output_at(d, x, y);
    if (!out) return (FgRect){0, 0, 1, 1};
    struct wlr_box box;
    struct Monitor *m = out->data;
    if (usable && m && m->usable.width > 0) box = m->usable;
    else wlr_output_layout_get_box(d->layout, out, &box);
    return (FgRect){box.x, box.y, box.width, box.height};
}

/* The top bar and a bottom dock take their space first, so the bar spans the whole display beside a dock on the left
 * or right, whichever was mapped first. Surfaces that reserve nothing get what is left. */
static int arrange_step(struct wlr_layer_surface_v1 *surface) {
    if (surface->current.exclusive_zone <= 0) return 2;
    enum wlr_edges edge = wlr_layer_surface_v1_get_exclusive_edge(surface);
    return edge == WLR_EDGE_LEFT || edge == WLR_EDGE_RIGHT ? 1 : 0;
}

static void arrange(struct Desktop *d) {
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        struct Monitor *m = lo->output->data;
        if (!m) continue;
        struct wlr_box full;
        wlr_output_layout_get_box(d->layout, lo->output, &full);
        m->usable = full;
        for (int step = 0; step < 3; ++step) {
            struct Panel *p;
            wl_list_for_each(p, &d->panels, link) {
                if (p->surface->output != lo->output || !p->surface->initialized ||
                    arrange_step(p->surface) != step) continue;
                struct wlr_box avail = m->usable;
                wlr_scene_layer_surface_v1_configure(p->scene, &full, &avail);
                if (p->mapped) m->usable = avail;
            }
        }
    }
}

void fg_wl_layout_changed(struct Desktop *d) {
    fg_wl_motion_cancel_all(d);
    fg_wl_aside_return_all(d);
    fg_wl_overview_end(d, NULL);
    fg_wl_lock_arrange(d);
    arrange(d);
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (!w->mapped) continue;
        FgRect box = fg_wl_geometry(w);
        bool lost = !wlr_output_layout_output_at(d->layout, box.x + 1, box.y + 1);
        double x = box.x + 1, y = box.y + 1;
        if (lost) {
            FgRect area = fg_wl_area(d, d->cursor->x, d->cursor->y, true);
            x = area.x + 1;
            y = area.y + 1;
            box.x = area.x; box.y = area.y;
        }
        /* Snapped and maximized windows keep their zone on whichever display now holds them. */
        if (w->fixed && w->zone != FG_ZONE_NONE) fg_wl_snap(w, w->zone, x, y);
        else if (w->fixed && w->zone == FG_ZONE_NONE) fg_wl_place(w, fg_wl_area(d, x, y, false));
        else if (lost) fg_wl_place(w, box);
    }
}

static void layout_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, layout_change);
    if (!d->changing_outputs) {
        fg_wl_layout_changed(d);
        fg_wl_publish_outputs(d);
    }
}

/* STILLO_FRAME_STATS=1 logs, every five seconds, how long building and committing frames took. */
static void frame_stats(struct wlr_output *out, gint64 spent) {
    static int enabled = -1;
    static gint64 window_start, total, worst;
    static int frames, slow;
    if (enabled < 0) enabled = g_getenv("STILLO_FRAME_STATS") != NULL;
    if (!enabled) return;
    gint64 now = g_get_monotonic_time();
    if (!window_start) window_start = now;
    ++frames;
    total += spent;
    worst = MAX(worst, spent);
    if (spent > 16000) ++slow;
    if (now - window_start < 5 * G_USEC_PER_SEC) return;
    wlr_log(WLR_INFO, "Frame stats %s: %d frames, mean %.1f ms, worst %.1f ms, %d over 16 ms", out->name, frames,
            total / 1000.0 / frames, worst / 1000.0, slow);
    window_start = now;
    total = worst = 0;
    frames = slow = 0;
}

static void render_frame(struct Monitor *m) {
    gint64 started = g_get_monotonic_time();
    bool moving = !m->desktop->locked && fg_wl_motion_frame(m->desktop, g_get_monotonic_time());
    fg_wl_text_input_arrange();
    /* wlroots 0.18+ skips the commit when nothing is damaged, so only a frame that is actually
     * committed can carry the first locked picture. */
    bool first_locked_frame = m->desktop->locked && !m->lock_presented && !m->lock_frame_queued &&
                              wlr_scene_output_needs_frame(m->scene);
    if (first_locked_frame) {
        m->lock_frame_queued = true;
        // The nested X11 backend reports the pre-increment X Present serial (still so in wlroots 0.20).
        m->lock_frame_seq = m->output->commit_seq + (wlr_output_is_x11(m->output) ? 0 : 1);
    }
    bool committed = wlr_scene_output_commit(m->scene, NULL);
    /* Anything that moves a window over the dock damages the output, so frames are where to look. */
    if (committed) fg_wl_dock_overlap_update(m);
    frame_stats(m->output, g_get_monotonic_time() - started);
    if (!committed) {
        if (first_locked_frame) m->lock_frame_queued = false;
        if (moving) wlr_output_schedule_frame(m->output);
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(m->scene, &now);
    if (moving) wlr_output_schedule_frame(m->output);
}

static int virtual_refresh(struct Monitor *m) {
    if ((m->desktop->locked && !m->lock_presented) ||
        m->output->adaptive_sync_status != WLR_OUTPUT_ADAPTIVE_SYNC_DISABLED) return 0;
    return m->output->refresh;
}

static void virtual_present(struct wl_listener *listener, void *data) {
    struct Monitor *m = wl_container_of(listener, m, virtual_present);
    struct wlr_output_event_present *event = data;
    if (event->presented)
        fg_virtual_present(&m->pacing, virtual_refresh(m), g_get_monotonic_time());
}

static int delayed_frame(void *data) {
    struct Monitor *m = data;
    m->frame_delayed = false;
    if (m->output->enabled && !m->output->frame_pending) render_frame(m);
    return 0;
}

static void output_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Monitor *m = wl_container_of(listener, m, frame);
    if (m->frame_timer) {
        int delay = fg_virtual_delay_ms(&m->pacing, virtual_refresh(m), g_get_monotonic_time());
        if (delay > 0) {
            if (m->frame_delayed) return;
            if (wl_event_source_timer_update(m->frame_timer, delay) == 0) {
                m->frame_delayed = true;
                return;
            }
        } else if (m->frame_delayed) {
            wl_event_source_timer_update(m->frame_timer, 0);
            m->frame_delayed = false;
        }
    }
    render_frame(m);
}

static void output_request(struct wl_listener *listener, void *data) {
    struct Monitor *m = wl_container_of(listener, m, request);
    struct wlr_output_event_request_state *req = data;
    if (wlr_output_commit_state(m->output, req->state)) arrange(m->desktop);
}

/* ---- a display that drops off the link and comes back ----
 * Some monitors (a DisplayPort Samsung on beast) disconnect for a moment when they wake from standby, so
 * the lock screen lighting them again, or the monitor's own power saving, makes a new wlr_output. The
 * saved arrangement cannot help: the set of displays never changed, and changes are refused while locked.
 * So remember how each display was set up when it goes, and give the same display the same mode, scale,
 * rotation and place when it returns during this session. */
typedef struct {
    char *key;
    int width, height, refresh;
    float scale;
    enum wl_output_transform transform;
    int x, y;
    bool placed;
} Remembered;

static Remembered remembered[16];

static char *output_key(struct wlr_output *out) {
    return g_strdup_printf("%s|%s|%s|%s", out->name, out->make ? out->make : "", out->model ? out->model : "",
                           out->serial ? out->serial : "");
}

static Remembered *find_remembered(const char *key) {
    for (size_t i = 0; i < G_N_ELEMENTS(remembered); i++)
        if (remembered[i].key && strcmp(remembered[i].key, key) == 0) return &remembered[i];
    return NULL;
}

static void remember(struct Desktop *d, struct Monitor *m) {
    struct wlr_output *out = m->output;
    bool lit = out->enabled && out->width > 0;
    if (!lit && !m->lock_dark) return;
    g_autofree char *key = output_key(out);
    Remembered *r = find_remembered(key);
    if (!r) {
        static size_t next;
        r = &remembered[next++ % G_N_ELEMENTS(remembered)];
        g_free(r->key);
        memset(r, 0, sizeof(*r));
        r->key = g_steal_pointer(&key);
    }
    r->width = lit ? out->width : m->dark_width;
    r->height = lit ? out->height : m->dark_height;
    r->refresh = lit ? out->refresh : m->dark_refresh;
    if (lit && out->current_mode) {
        r->width = out->current_mode->width;
        r->height = out->current_mode->height;
        r->refresh = out->current_mode->refresh;
    } else if (!lit && m->dark_mode) {
        r->width = m->dark_mode->width;
        r->height = m->dark_mode->height;
        r->refresh = m->dark_mode->refresh;
    }
    r->scale = out->scale;
    r->transform = out->transform;
    struct wlr_output_layout_output *lo = wlr_output_layout_get(d->layout, out);
    r->placed = lo != NULL;
    if (lo) {
        r->x = lo->x;
        r->y = lo->y;
    }
}

/* Mode, scale and rotation as before; false when the display no longer takes them. */
static bool recall(struct wlr_output *out, const Remembered *r) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    struct wlr_output_mode *mode, *found = NULL;
    wl_list_for_each(mode, &out->modes, link) {
        if (mode->width == r->width && mode->height == r->height &&
            (!found || abs(mode->refresh - r->refresh) < abs(found->refresh - r->refresh)))
            found = mode;
    }
    if (found) wlr_output_state_set_mode(&state, found);
    else if (wl_list_empty(&out->modes)) wlr_output_state_set_custom_mode(&state, r->width, r->height, r->refresh);
    else {
        wlr_output_state_finish(&state);
        return false;
    }
    wlr_output_state_set_scale(&state, r->scale);
    wlr_output_state_set_transform(&state, r->transform);
    bool ok = wlr_output_test_state(out, &state) && wlr_output_commit_state(out, &state);
    wlr_output_state_finish(&state);
    if (ok) wlr_log(WLR_INFO, "%s came back: %dx%d, scale %.2f, as before", out->name, r->width, r->height, r->scale);
    return ok;
}

static void output_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Monitor *m = wl_container_of(listener, m, destroy);
    remember(m->desktop, m);
    if (fg_wl_overview_on_output(m->desktop, m->output)) fg_wl_overview_end(m->desktop, NULL);
    fg_wl_toplevel_output_gone(m->desktop, m->output);
    struct Panel *p, *next;
    wl_list_for_each_safe(p, next, &m->desktop->panels, link) {
        if (p->surface->output == m->output) wlr_layer_surface_v1_destroy(p->surface);
    }
    wl_list_remove(&m->link);
    fg_wl_lock_arrange(m->desktop);
    fg_wl_publish_outputs(m->desktop);
    m->output->data = NULL;
    if (m->frame_timer) {
        wl_event_source_remove(m->frame_timer);
        wl_list_remove(&m->virtual_present.link);
    }
    wl_list_remove(&m->frame.link);
    wl_list_remove(&m->request.link);
    wl_list_remove(&m->present.link);
    wl_list_remove(&m->destroy.link);
    free(m);
}

/* A first scale for a display Stillo has not seen before: 1.5 for dense built-in panels such as Retina MacBooks
 * (2880x1800 on 15 inches is about 220 pixels per inch; 2 makes everything too large there), 2 for the densest
 * (4K on 13 to 15 inches), 1 for everything else. The Displays page or a saved layout replaces it. Like sway, only
 * tall high-density panels count, so a 4K monitor on a desk stays at 1. */
static float first_scale(const struct wlr_output *out, const struct wlr_output_mode *mode) {
    if (!mode || out->phys_width <= 0 || out->phys_height <= 0) return 1;
    double dpi_w = mode->width * 25.4 / out->phys_width, dpi_h = mode->height * 25.4 / out->phys_height;
    /* Some EDIDs give the aspect ratio in centimetres instead of a size: ignore anything smaller than 10 cm. */
    if (out->phys_width < 100 || out->phys_height < 60) return 1;
    if (mode->height < 1200 || dpi_w < 192 || dpi_h < 192) return 1;
    return dpi_w >= 260 && dpi_h >= 260 ? 2.0f : 1.5f;
}

static void new_output(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, output);
    struct wlr_output *out = data;
    if (!wlr_output_init_render(out, d->allocator, d->renderer)) return;
    g_autofree char *key = output_key(out);
    const Remembered *before = find_remembered(key);
    bool recalled = before && recall(out, before);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    struct wlr_output_mode *preferred = wlr_output_preferred_mode(out);
    if (preferred) wlr_output_state_set_mode(&state, preferred);
    float scale = recalled ? before->scale : first_scale(out, preferred);
    if (!recalled && scale != 1) {
        wlr_output_state_set_scale(&state, scale);
        wlr_log(WLR_INFO, "%s: %dx%d on %dx%d mm, starting at scale %.2f", out->name, preferred->width,
                preferred->height, out->phys_width, out->phys_height, scale);
    }
    bool ok = recalled || (wlr_output_test_state(out, &state) && wlr_output_commit_state(out, &state));
    /* The preferred mode can be refused (link bandwidth with two large displays on one GPU, a bad EDID):
     * try the display's other modes, largest first as listed, rather than leave it dark. */
    struct wlr_output_mode *mode;
    if (!ok) wl_list_for_each(mode, &out->modes, link) {
        if (mode == preferred) continue;
        wlr_output_state_set_mode(&state, mode);
        if (wlr_output_test_state(out, &state) && wlr_output_commit_state(out, &state)) {
            wlr_log(WLR_INFO, "%s: preferred mode refused, using %dx%d@%d mHz", out->name, mode->width,
                    mode->height, mode->refresh);
            ok = true;
            break;
        }
    }
    wlr_output_state_finish(&state);
    if (!ok) { wlr_log(WLR_ERROR, "Cannot enable %s", out->name); return; }
    struct Monitor *m = calloc(1, sizeof(*m));
    if (!m) return;
    m->desktop = d;
    m->output = out;
    out->data = m;
    m->scene = wlr_scene_output_create(d->scene, out);
    if (!m->scene) { out->data = NULL; free(m); return; }
    wl_list_insert(&d->monitors, &m->link);
    struct wlr_output_layout_output *lo = recalled && before->placed
        ? wlr_output_layout_add(d->layout, out, before->x, before->y)
        : wlr_output_layout_add_auto(d->layout, out);
    wlr_scene_output_layout_add_output(d->scene_layout, lo, m->scene);
    if (wlr_output_is_drm(out) && g_str_has_prefix(out->name, "Virtual-")) {
        m->frame_timer = wl_event_loop_add_timer(out->event_loop, delayed_frame, m);
        if (m->frame_timer) watch(&out->events.present, &m->virtual_present, virtual_present);
    }
    watch(&out->events.present, &m->present, fg_wl_lock_present);
    watch(&out->events.frame, &m->frame, output_frame);
    watch(&out->events.request_state, &m->request, output_request);
    watch(&out->events.destroy, &m->destroy, output_destroy);
    wlr_log(WLR_INFO, "Stillo output %s: %dx%d", out->name, out->width, out->height);
}

static struct wlr_scene_tree *panel_parent(struct Panel *p) {
    struct Desktop *d = p->desktop;
    enum zwlr_layer_shell_v1_layer layer = p->surface->current.layer;
    /* The overview covers every output, so every bar and dock stays above it. */
    if (layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP && d->overview_output)
        return d->overview_panels;
    return d->layers[layer];
}

void fg_wl_restack_panels(struct Desktop *d) {
    struct Panel *p;
    wl_list_for_each(p, &d->panels, link) {
        if (p->surface->initialized) wlr_scene_node_reparent(&p->scene->tree->node, panel_parent(p));
    }
}

static void layer_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Panel *p = wl_container_of(listener, p, commit);
    if (p->surface->initial_commit || p->surface->current.committed) {
        wlr_scene_node_reparent(&p->scene->tree->node, panel_parent(p));
        arrange(p->desktop);
        if (p->desktop->overview && p->desktop->keyboard_panel == p &&
            !p->surface->current.keyboard_interactive && fg_wl_on_search(p->desktop, p->surface->surface)) {
            p->desktop->keyboard_panel = NULL;
            wlr_seat_keyboard_notify_clear_focus(p->desktop->seat);
            fg_wl_overview_close(p->desktop, NULL);
        }
    }
}

static void layer_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct Panel *p = wl_container_of(listener, p, map);
    p->mapped = true;
    if (strcmp(p->surface->namespace, "stillo-dock") == 0) {
        /* A new dock (or a restarted shell) needs to hear the current state once. */
        struct Monitor *m;
        wl_list_for_each(m, &p->desktop->monitors, link) if (m->output == p->surface->output) m->dock_known = false;
    }
    arrange(p->desktop);
    if (!p->desktop->locked && p->surface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
        p->desktop->keyboard_panel = p;
        fg_wl_enter(p->desktop, p->surface->surface);
        if (fg_wl_on_search(p->desktop, p->surface->surface)) fg_wl_overview_search_ready(p->desktop);
    } else if (!p->desktop->locked && p->desktop->keyboard_panel == NULL &&
               p->surface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
               p->surface->namespace && strcmp(p->surface->namespace, "stillo-agent") == 0) {
        /* The agent overlay takes the keyboard when it opens but gives it up when another window is clicked. */
        fg_wl_enter(p->desktop, p->surface->surface);
    }
}

static void layer_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct Panel *p = wl_container_of(listener, p, unmap);
    p->mapped = false;
    if (p->desktop->keyboard_panel == p) {
        p->desktop->keyboard_panel = NULL;
        if (p->desktop->overview && fg_wl_on_search(p->desktop, p->surface->surface))
            fg_wl_overview_close(p->desktop, NULL);
        if (!p->desktop->overview) fg_wl_refocus(p->desktop);
    } else if (p->desktop->seat->keyboard_state.focused_surface == p->surface->surface) {
        fg_wl_refocus(p->desktop);
    }
    arrange(p->desktop);
}

static void layer_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Panel *p = wl_container_of(listener, p, destroy);
    struct Desktop *d = p->desktop;
    wl_list_remove(&p->link);
    wl_list_remove(&p->map.link);
    wl_list_remove(&p->unmap.link);
    wl_list_remove(&p->commit.link);
    wl_list_remove(&p->destroy.link);
    free(p);
    arrange(d);
}

static void new_layer(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, layer);
    struct wlr_layer_surface_v1 *s = data;
    if (!s->output) s->output = output_at(d, d->cursor->x, d->cursor->y);
    if (!s->output) { wlr_layer_surface_v1_destroy(s); return; }
    struct Panel *p = calloc(1, sizeof(*p));
    if (!p) { wl_client_post_no_memory(wl_resource_get_client(s->resource)); return; }
    p->surface = s;
    p->desktop = d;
    p->scene = wlr_scene_layer_surface_v1_create(d->layers[s->pending.layer], s);
    if (!p->scene) { free(p); wlr_layer_surface_v1_destroy(s); return; }
    s->data = p->scene->tree;
    wl_list_insert(&d->panels, &p->link);
    watch(&s->surface->events.map, &p->map, layer_map);
    watch(&s->surface->events.unmap, &p->unmap, layer_unmap);
    watch(&s->surface->events.commit, &p->commit, layer_commit);
    watch(&s->events.destroy, &p->destroy, layer_destroy);
    if (s->initialized) arrange(d);
}

/* Xwayland's root window has no cursor of its own: an X11 app that leaves its pointer unset (Chromium and
 * Electron do for the normal arrow) would show none. Give the root the theme's arrow once Xwayland is up. */
static void xwayland_cursor(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, xwayland_cursor);
    struct wlr_xcursor *arrow = wlr_xcursor_manager_get_xcursor(d->xcursors, "default", 1);
    if (!arrow) arrow = wlr_xcursor_manager_get_xcursor(d->xcursors, "left_ptr", 1);
    if (!arrow || !arrow->image_count) return;
    struct wlr_xcursor_image *image = arrow->images[0];
    wlr_xwayland_set_cursor(d->xwayland_server, wlr_xcursor_image_get_buffer(image), image->hotspot_x, image->hotspot_y);
}

/* A renderer for the backend. Without a working GPU renderer (a virtual machine's graphics adapter without 3D,
 * such as VirtualBox's VMSVGA, or a GPU without a Mesa driver), wlroots gives up; fall back to its software
 * renderer, which draws into the display's dumb buffers, and tell apps to use Mesa's software OpenGL too. */
static struct wlr_renderer *create_renderer(struct wlr_backend *backend) {
    struct wlr_renderer *renderer = wlr_renderer_autocreate(backend);
    if (renderer)
        return renderer;
    wlr_log(WLR_ERROR, "Stillo: no GPU renderer could start, drawing in software instead");
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    return wlr_pixman_renderer_create();
}

/* The GPU can be lost: a driver reset, or NVIDIA after suspend without preserved video memory. wlroots then
 * reports the renderer lost, and every frame drawn with it fails, so the screens froze on their last picture
 * until the session was killed. Start a new renderer and allocator, give them to the compositor and every
 * output, and only then drop the old ones (as sway does). */
static void renderer_lost(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *d = wl_container_of(listener, d, renderer_lost);
    wlr_log(WLR_ERROR, "Stillo: the GPU renderer was lost, starting a new one");
    struct wlr_renderer *renderer = create_renderer(d->backend);
    if (!renderer) {
        wlr_log(WLR_ERROR, "Stillo: could not start a new renderer");
        return;
    }
    struct wlr_allocator *allocator = wlr_allocator_autocreate(d->backend, renderer);
    if (!allocator) {
        wlr_log(WLR_ERROR, "Stillo: could not start a new allocator");
        wlr_renderer_destroy(renderer);
        return;
    }
    struct wlr_renderer *old_renderer = d->renderer;
    struct wlr_allocator *old_allocator = d->allocator;
    d->renderer = renderer;
    d->allocator = allocator;
    wl_list_remove(&d->renderer_lost.link);
    watch(&renderer->events.lost, &d->renderer_lost, renderer_lost);
    wlr_compositor_set_renderer(d->compositor, renderer);
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) {
        if (!wlr_output_init_render(m->output, allocator, renderer))
            wlr_log(WLR_ERROR, "Stillo: could not render to %s with the new renderer", m->output->name);
        wlr_output_schedule_frame(m->output);
    }
    fg_wl_toplevels_renderer_changed(d); /* window captures render with the old renderer */
    wlr_allocator_destroy(old_allocator);
    wlr_renderer_destroy(old_renderer);
    /* Windows that draw again come back by themselves. The bar, dock and wallpaper only draw when something
     * changes, and wlroots keeps no copy of their old pictures to show with the new renderer. */
    fg_restart_shell();
    wlr_log(WLR_INFO, "Stillo: new renderer running");
}

void fg_wl_renderer_lost(struct Desktop *d) {
    renderer_lost(&d->renderer_lost, NULL);
}

/* SIGTERM and SIGINT end the session cleanly. A handler for the whole process turns them into a byte on a
 * pipe that the event loop reads, whichever thread the kernel delivers them to (GLib, EGL and PipeWire start
 * threads of their own). The signals are not blocked for a signalfd (wl_event_loop_add_signal): a blocked
 * mask survives fork and exec, so Xwayland, the tray bridge and apps restored at login all started with
 * SIGTERM and SIGINT blocked, could not be stopped politely at sign-out, and Ctrl+C did nothing in them. */
static int quit_pipe[2] = {-1, -1};

static void quit_on_any_thread(int signal) {
    int saved = errno;
    unsigned char byte = (unsigned char)signal;
    if (write(quit_pipe[1], &byte, 1) < 0) {
    }
    errno = saved;
}

static int quit_from_pipe(int fd, uint32_t mask, void *data) {
    (void)mask;
    unsigned char byte;
    while (read(fd, &byte, 1) > 0) {
    }
    wl_display_terminate(data);
    return 0;
}

int fg_wayland_run(void) {
    struct Desktop d = {0};
    wlr_log_init(WLR_INFO, NULL);
    wl_list_init(&d.monitors);
    wl_list_init(&d.views);
    wl_list_init(&d.panels);
    wl_list_init(&d.keyboards);
    d.display = wl_display_create();
    if (!d.display) return 1;
    /* libwayland drops a client whose outgoing queue overflows its default 4 KiB ("error in client
     * communication"); a busy GTK client such as Settings then dies with a broken pipe or Error 71.
     * Let queues grow to 1 MiB, as other wlroots compositors do. */
#if WAYLAND_VERSION_MAJOR > 1 || WAYLAND_VERSION_MINOR >= 23
    wl_display_set_default_max_buffer_size(d.display, 1024 * 1024);
#endif
    /* Catch SIGTERM and SIGINT before any display is lit, so even an early stop hands them back cleanly. */
    struct wl_event_loop *loop = wl_display_get_event_loop(d.display);
    struct wl_event_source *quit_source = NULL;
    if (pipe(quit_pipe) == 0) {
        for (int i = 0; i < 2; ++i) {
            fcntl(quit_pipe[i], F_SETFD, FD_CLOEXEC);
            fcntl(quit_pipe[i], F_SETFL, O_NONBLOCK);
        }
        quit_source = wl_event_loop_add_fd(loop, quit_pipe[0], WL_EVENT_READABLE, quit_from_pipe, d.display);
        struct sigaction action = {.sa_handler = quit_on_any_thread, .sa_flags = SA_RESTART};
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, NULL);
        sigaction(SIGINT, &action, NULL);
        sigset_t stop;
        sigemptyset(&stop);
        sigaddset(&stop, SIGTERM);
        sigaddset(&stop, SIGINT);
        pthread_sigmask(SIG_UNBLOCK, &stop, NULL); /* in case whoever started the session left them blocked */
    }
    d.backend = wlr_backend_autocreate(wl_display_get_event_loop(d.display), &d.session);
    if (!d.backend) return 1;
    if (d.session && !getenv("WLR_RENDERER") && fg_virtio_2d_only("/sys")) {
        wlr_log(WLR_INFO, "Stillo: using Pixman for 2D virtio graphics");
        setenv("WLR_RENDERER", "pixman", 0);
    }
    d.renderer = create_renderer(d.backend);
    if (!d.renderer || !wlr_renderer_init_wl_display(d.renderer, d.display)) return 1;
    d.allocator = wlr_allocator_autocreate(d.backend, d.renderer);
    if (!d.allocator) return 1;
    watch(&d.renderer->events.lost, &d.renderer_lost, renderer_lost);
    struct wlr_compositor *compositor = wlr_compositor_create(d.display, 5, d.renderer);
    d.compositor = compositor;
    fg_wl_sync_init(d.display, d.backend, d.renderer);
    wlr_subcompositor_create(d.display);
    wlr_data_device_manager_create(d.display);
    wlr_primary_selection_v1_device_manager_create(d.display);
    /* Clipboard managers and command-line tools (wl-copy, wl-paste, clipboard history plugins) read and set
     * the selection through data-control, as on other wlroots desktops. */
    wlr_data_control_manager_v1_create(d.display);
    wlr_ext_data_control_manager_v1_create(d.display, 1);
    wlr_viewporter_create(d.display);
    /* Scene surfaces report real output presentation and discard events automatically. */
    wlr_presentation_create(d.display, d.backend, 2);
    /* Clients that know it (GTK 4, Firefox, Chromium) draw at 1.5 directly instead of at 2 scaled down. The scene
     * tells each surface its display's scale. */
    wlr_fractional_scale_manager_v1_create(d.display, 1);
    d.scene = wlr_scene_create();
    fg_wl_gamma_init(&d);
    d.layout = wlr_output_layout_create(d.display);
    d.scene_layout = wlr_scene_attach_output_layout(d.scene, d.layout);
    wlr_xdg_output_manager_v1_create(d.display, d.layout);
    d.normal_tree = wlr_scene_tree_create(&d.scene->tree);
    for (int i = 0; i < 4; ++i) {
        if (i == ZWLR_LAYER_SHELL_V1_LAYER_TOP) d.windows = wlr_scene_tree_create(d.normal_tree);
        if (i == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
            d.fullscreen = wlr_scene_tree_create(d.normal_tree);
            d.pinned = wlr_scene_tree_create(d.normal_tree);
            d.popups = wlr_scene_tree_create(d.normal_tree);
            d.overview_tree = wlr_scene_tree_create(d.normal_tree);
            // The active output's bar and dock move here while its overview is open.
            d.overview_panels = wlr_scene_tree_create(d.normal_tree);
        }
        d.layers[i] = wlr_scene_tree_create(d.normal_tree);
    }
    d.switcher_tree = wlr_scene_tree_create(d.normal_tree); /* Alt+Tab, above every layer */
    fg_wl_workspaces_init(&d);
    d.lock_tree = wlr_scene_tree_create(&d.scene->tree);
    fg_wl_lock_init(&d);
    d.seat = wlr_seat_create(d.display, "seat0");
    fg_wl_text_input_init(&d);
    d.cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(d.cursor, d.layout);
    d.xcursors = wlr_xcursor_manager_create(NULL, 24);
    wlr_xcursor_manager_load(d.xcursors, 1);
    fg_wl_setup_input(&d);
    fg_wl_gestures_init(&d);
    d.shortcut_inhibits = wlr_keyboard_shortcuts_inhibit_v1_create(d.display);
    if (d.shortcut_inhibits) watch(&d.shortcut_inhibits->events.new_inhibitor, &d.new_inhibitor, fg_wl_new_inhibitor);
    /* Games: raw relative motion plus locked (mouse look) and confined pointers, for Wayland clients and for
     * X11 games through Xwayland, which needs both globals before it starts (constraints.c). */
    fg_wl_constraints_init(&d);
    /* xdg-activation: a running app asked to come forward (Settings opened again from the gear, a link
     * opened in a browser that is already running) is raised instead of staying behind (activation.c). */
    fg_wl_activation_init(&d);
    struct wlr_xdg_shell *xdg = wlr_xdg_shell_create(d.display, 3);
    struct wlr_xdg_decoration_manager_v1 *decorations = wlr_xdg_decoration_manager_v1_create(d.display);
    if (decorations) watch(&decorations->events.new_toplevel_decoration, &d.new_decoration, fg_wl_new_decoration);
    struct wlr_layer_shell_v1 *layer = wlr_layer_shell_v1_create(d.display, 4);
    watch(&xdg->events.new_toplevel, &d.xdg_toplevel, fg_wl_new_xdg_toplevel);
    watch(&xdg->events.new_popup, &d.xdg_popup, fg_wl_new_xdg_popup);
    watch(&layer->events.new_surface, &d.layer, new_layer);
    fg_wl_output_management_init(&d);
    fg_wl_interop_init(&d);
    fg_wl_global_keys_init(&d);
    fg_wl_toplevels_init(&d);
    watch(&d.layout->events.change, &d.layout_change, layout_changed);
    watch(&d.backend->events.new_output, &d.output, new_output);
    const char *name = wl_display_add_socket_auto(d.display);
    if (!name || !wlr_backend_start(d.backend)) return 1;
    setenv("WAYLAND_DISPLAY", name, 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    struct wlr_xwayland *x = wlr_xwayland_create(d.display, compositor, true);
    if (x) {
        wlr_xwayland_set_seat(x, d.seat);
        watch(&x->events.new_surface, &d.xwayland, fg_wl_new_xwindow);
        watch(&x->events.ready, &d.xwayland_ready, fg_wl_tray_ready);
        d.xwayland_server = x;
        watch(&x->events.ready, &d.xwayland_cursor, xwayland_cursor);
        setenv("DISPLAY", x->display_name, 1);
    }
    wlr_cursor_set_xcursor(d.cursor, d.xcursors, "left_ptr");
    /* A headless protocol test has its own private clients. Do not autostart
     * applications or restore a user session on that test display. */
    bool test_display = !d.session && g_strcmp0(getenv("WLR_BACKENDS"), "headless") == 0 &&
                        g_strcmp0(getenv("STILLO_TEST_NO_SHELL"), "1") == 0;
    if (!test_display) {
        fg_start_shell();
        fg_wl_session_start(&d);
    }
    wl_display_run(d.display);
    /* Signing out must always end the session, so the login screen gets the displays back: if tearing down
     * hangs (a stuck client, a driver call that never returns), the default action of SIGALRM ends the
     * process and the kernel and logind release the devices. */
    signal(SIGALRM, SIG_DFL);
    alarm(15);
    if (!test_display) fg_wl_session_stop(&d);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    if (quit_source) wl_event_source_remove(quit_source);
    if (quit_pipe[0] >= 0) {
        close(quit_pipe[0]);
        close(quit_pipe[1]);
    }
    fg_wl_overview_end(&d, NULL);
    fg_wl_borders_finish();
    wl_display_destroy_clients(d.display);
    fg_wl_text_input_finish();
    fg_wl_interop_finish();
    fg_wl_global_keys_finish();
    fg_wl_toplevels_finish();
    /* wlroots 0.19+ asserts that nothing still listens to an object it destroys. */
    wl_list_remove(&d.xdg_toplevel.link);
    if (decorations) wl_list_remove(&d.new_decoration.link);
    wl_list_remove(&d.xdg_popup.link);
    wl_list_remove(&d.layer.link);
    if (x) {
        wl_list_remove(&d.xwayland.link);
        wl_list_remove(&d.xwayland_ready.link);
        wl_list_remove(&d.xwayland_cursor.link);
        fg_wl_tray_stop(&d);
        wlr_xwayland_destroy(x);
    }
    fg_wl_gestures_finish(&d);
    fg_wl_shutdown_input(&d);
    fg_wl_constraints_finish(&d);
    wl_list_remove(&d.output.link);
    /* wlroots leaves CRTCs lit on exit and then removes the framebuffers they scan out. Some drivers
     * (NVIDIA's at least) can be left in a state the next display server does not recover from, so on a
     * real VT turn every output off first and hand over dark, cleanly disabled displays. */
    if (d.session && d.session->active) {
        struct Monitor *m;
        wl_list_for_each(m, &d.monitors, link) {
            struct wlr_output_state off;
            wlr_output_state_init(&off);
            wlr_output_state_set_enabled(&off, false);
            if (wlr_output_commit_state(m->output, &off))
                wlr_log(WLR_INFO, "Turned off %s before exit", m->output->name);
            else
                wlr_log(WLR_ERROR, "Could not turn off %s before exit", m->output->name);
            wlr_output_state_finish(&off);
        }
    }
    wlr_backend_destroy(d.backend);
    wlr_cursor_destroy(d.cursor);
    wlr_xcursor_manager_destroy(d.xcursors);
    if (d.shortcut_inhibits) wl_list_remove(&d.new_inhibitor.link);
    fg_wl_activation_finish(&d);
    wl_list_remove(&d.layout_change.link);
    wlr_output_layout_destroy(d.layout);
    wlr_scene_node_destroy(&d.scene->tree.node);
    wlr_allocator_destroy(d.allocator);
    wl_list_remove(&d.renderer_lost.link);
    wlr_renderer_destroy(d.renderer);
    if (d.new_lock.notify) wl_list_remove(&d.new_lock.link);
    if (d.output_manager) {
        wl_list_remove(&d.output_test.link);
        wl_list_remove(&d.output_apply.link);
    }
    wl_display_destroy(d.display);
    return 0;
}
