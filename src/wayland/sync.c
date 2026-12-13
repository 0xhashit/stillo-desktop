/* Explicit GPU synchronization (linux-drm-syncobj-v1).
 *
 * NVIDIA's driver does not attach implicit fences to the buffers clients hand over, so without this
 * protocol the compositor can sample a window's buffer before the client's GPU work on it has finished.
 * That showed on real NVIDIA screens as large stale or black blocks over windows, flashing title-bar
 * buttons and old frames left on screen. GNOME and sway offer the protocol; Stillo now does too.
 *
 * The scene surface of a window waits for the client's acquire point and reports when the frame that
 * read the buffer is done. Stillo also shows client buffers on extra nodes (rounded-corner strips,
 * motion and overview snapshots); fg_wl_show_surface_buffer gives those nodes the same treatment. */
#include "internal.h"
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/util/log.h>

static struct wlr_linux_drm_syncobj_manager_v1 *manager;

void fg_wl_sync_init(struct wl_display *display, struct wlr_backend *backend, struct wlr_renderer *renderer) {
    int drm_fd = wlr_renderer_get_drm_fd(renderer);
    if (drm_fd < 0 || !renderer->features.timeline || !backend->features.timeline) {
        wlr_log(WLR_INFO, "Stillo: explicit sync unavailable (renderer %d, backend %d)", renderer->features.timeline,
                backend->features.timeline);
        return;
    }
    manager = wlr_linux_drm_syncobj_manager_v1_create(display, 1, drm_fd);
    wlr_log(manager ? WLR_INFO : WLR_ERROR, "Stillo: explicit sync %s", manager ? "enabled" : "could not start");
}

/* One per extra node that shows a client's buffer: adds that node's renders to the buffer's release. */
struct Shared {
    struct wlr_scene_buffer *node;
    struct wlr_surface *surface;
    struct wl_listener sample, node_destroy, surface_destroy;
    struct wl_list link;
};

static struct wl_list shared = {&shared, &shared};

static void forget(struct Shared *s) {
    wl_list_remove(&s->sample.link);
    wl_list_remove(&s->node_destroy.link);
    wl_list_remove(&s->surface_destroy.link);
    wl_list_remove(&s->link);
    free(s);
}

static void sampled(struct wl_listener *listener, void *data) {
    struct Shared *s = wl_container_of(listener, s, sample);
    const struct wlr_scene_output_sample_event *event = data;
    if (!event->release_timeline || !s->surface->buffer || s->node->buffer != &s->surface->buffer->base) return;
    struct wlr_linux_drm_syncobj_surface_v1_state *state = wlr_linux_drm_syncobj_v1_get_surface_state(s->surface);
    if (state)
        wlr_linux_drm_syncobj_v1_state_add_release_point(state, event->release_timeline, event->release_point,
                                                         event->output->output->event_loop);
}

static void node_gone(struct wl_listener *listener, void *data) {
    (void)data;
    struct Shared *s = wl_container_of(listener, s, node_destroy);
    forget(s);
}

static void surface_gone(struct wl_listener *listener, void *data) {
    (void)data;
    struct Shared *s = wl_container_of(listener, s, surface_destroy);
    forget(s);
}

static void follow(struct wlr_scene_buffer *node, struct wlr_surface *surface) {
    struct Shared *s;
    wl_list_for_each(s, &shared, link) {
        if (s->node != node) continue;
        if (s->surface == surface) return;
        forget(s);
        break;
    }
    s = calloc(1, sizeof(*s));
    if (!s) return;
    s->node = node;
    s->surface = surface;
    s->sample.notify = sampled;
    wl_signal_add(&node->events.output_sample, &s->sample);
    s->node_destroy.notify = node_gone;
    wl_signal_add(&node->node.events.destroy, &s->node_destroy);
    s->surface_destroy.notify = surface_gone;
    wl_signal_add(&surface->events.destroy, &s->surface_destroy);
    wl_list_insert(&shared, &s->link);
}

void fg_wl_show_surface_buffer(struct wlr_scene_buffer *node, struct wlr_surface *surface,
                               const pixman_region32_t *damage) {
    if (!node) return;
    if (!surface || !surface->buffer) {
        wlr_scene_buffer_set_buffer(node, NULL);
        return;
    }
    struct wlr_scene_buffer_set_buffer_options options = {.damage = damage};
    struct wlr_linux_drm_syncobj_surface_v1_state *state = wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if (state) {
        options.wait_timeline = state->acquire_timeline;
        options.wait_point = state->acquire_point;
    }
    wlr_scene_buffer_set_buffer_with_options(node, &surface->buffer->base, &options);
    if (manager) follow(node, surface);
}

struct wlr_scene_buffer *fg_wl_surface_buffer_node(struct wlr_scene_tree *parent, struct wlr_surface *surface) {
    struct wlr_scene_buffer *node = wlr_scene_buffer_create(parent, NULL);
    fg_wl_show_surface_buffer(node, surface, NULL);
    return node;
}
