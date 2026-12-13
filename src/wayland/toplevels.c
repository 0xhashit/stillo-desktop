// Publish mapped application windows through wlr-foreign-toplevel-management so the dock
// can show running apps and activate, minimize or close their windows.
#include "motion.h"
#include "../core/app-profile.h"
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/log.h>
#include <glib.h>

/* Screen sharing (xdg-desktop-portal-wlr and stillo-share-picker): windows are listed through
 * ext-foreign-toplevel-list and captured through ext-image-copy-capture. Each shared window gets a
 * scene of its own that holds only its surfaces, so overlapping windows, the bar and the dock never
 * show in the stream, and a window on another workspace or behind others still streams. */
static struct {
    struct Desktop *desktop;
    struct wlr_ext_foreign_toplevel_list_v1 *list;
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1 *sources;
    struct wl_listener new_request;
} share;

struct Toplevel {
    struct Window *window;
    struct wlr_foreign_toplevel_handle_v1 *handle;
    struct wlr_output *output;
    struct wlr_surface *icon_surface;
    struct wlr_box icon;
    struct wl_listener activate, close, minimize, rectangle, title, app_id, icon_destroy;
    char profile[256]; /* the owning process's app profile, or empty */
    struct wlr_ext_foreign_toplevel_handle_v1 *ext;
    struct wlr_scene *capture_scene; /* only this window's surfaces, made when it is first shared */
    struct wlr_scene_tree *capture_tree;
    struct wlr_box capture_clip;
    struct wlr_ext_image_capture_source_v1 *capture;
    struct wl_listener capture_destroy, capture_commit, capture_needs_frame;
    struct wlr_output *capture_output; /* wlroots' private output the window is drawn into for capture */
};

static const char *title_of(struct Window *w) {
    const char *title = w->xdg ? w->xdg->title : w->x11->title;
    return title ? title : "";
}

static const char *app_of(struct Window *w) {
    const char *id = w->xdg ? w->xdg->app_id : w->x11->class;
    return id ? id : "";
}

/* An app started in a profile keeps its own app id; the dock reads the profile after the mark. */
static void read_profile(struct Toplevel *t) {
    struct Window *w = t->window;
    pid_t pid = 0;
    if (w->xdg) wl_client_get_credentials(wl_resource_get_client(w->xdg->base->resource), &pid, NULL, NULL);
    else pid = w->x11->pid;
    if (!fg_app_profile_of_pid(pid, t->profile, sizeof t->profile)) t->profile[0] = '\0';
}

static void publish_app_id(struct Toplevel *t) {
    const char *id = app_of(t->window);
    if (!t->profile[0]) {
        wlr_foreign_toplevel_handle_v1_set_app_id(t->handle, id);
        return;
    }
    size_t length = strlen(id) + sizeof FG_APP_PROFILE_MARK + strlen(t->profile);
    char *tagged = malloc(length);
    if (!tagged) return;
    snprintf(tagged, length, "%s" FG_APP_PROFILE_MARK "%s", id, t->profile);
    wlr_foreign_toplevel_handle_v1_set_app_id(t->handle, tagged);
    free(tagged);
}

static void request_activate(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, activate);
    struct Desktop *d = t->window->desktop;
    if (d->locked) return;
    if (d->overview) fg_wl_overview_close(d, t->window);
    else fg_wl_focus(d, t->window);
}

static void request_close(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, close);
    if (t->window->xdg) wlr_xdg_toplevel_send_close(t->window->xdg);
    else wlr_xwayland_surface_close(t->window->x11);
}

static void request_minimize(struct wl_listener *listener, void *data) {
    struct Toplevel *t = wl_container_of(listener, t, minimize);
    struct wlr_foreign_toplevel_handle_v1_minimized_event *e = data;
    fg_wl_minimize(t->window, e->minimized, true);
    if (!e->minimized) fg_wl_focus(t->window->desktop, t->window);
}

static void forget_icon(struct Toplevel *t) {
    if (!t->icon_surface) return;
    wl_list_remove(&t->icon_destroy.link);
    t->icon_surface = NULL;
}

static void icon_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, icon_destroy);
    forget_icon(t);
}

static void set_rectangle(struct wl_listener *listener, void *data) {
    struct Toplevel *t = wl_container_of(listener, t, rectangle);
    struct wlr_foreign_toplevel_handle_v1_set_rectangle_event *e = data;
    forget_icon(t);
    if (!e->surface || e->width <= 0 || e->height <= 0) return;
    t->icon_surface = e->surface;
    t->icon = (struct wlr_box){e->x, e->y, e->width, e->height};
    watch(&e->surface->events.destroy, &t->icon_destroy, icon_destroyed);
}

static void names_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, title);
    fg_wl_toplevel_sync(t->window);
}

static void app_changed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, app_id);
    fg_wl_toplevel_sync(t->window);
}

static void capture_gone(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, capture_destroy);
    wl_list_remove(&t->capture_destroy.link);
    if (t->capture_output) wl_list_remove(&t->capture_needs_frame.link);
    t->capture_output = NULL;
    t->capture = NULL;
}

/* A new capture session asks for a frame at once, but wlroots' scene-node source only draws when the window
 * changed since its last picture: an idle window (a document, a slide) would never send its first frame and
 * the stream stayed empty. Damaging the window's capture scene makes the source draw it again. */
static void capture_needs_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, capture_needs_frame);
    if (!t->capture_tree) return;
    wlr_scene_node_set_enabled(&t->capture_tree->node, false);
    wlr_scene_node_set_enabled(&t->capture_tree->node, true);
}

/* A GTK window's surface includes its shadow: the stream shows only the window itself (its xdg geometry). */
static void clip_capture(struct Toplevel *t) {
    struct Window *w = t->window;
    if (!w->xdg || !t->capture_tree) return;
    struct wlr_box clip = w->xdg->base->geometry;
    if (wlr_box_equal(&clip, &t->capture_clip)) return;
    t->capture_clip = clip;
    wlr_scene_subsurface_tree_set_clip(&t->capture_tree->node, wlr_box_empty(&clip) ? NULL : &clip);
}

static void capture_committed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, capture_commit);
    clip_capture(t);
}

/* Ends every capture of the window: sessions see the source stop. */
static void drop_capture(struct Toplevel *t) {
    if (!t->capture_scene) return;
    if (t->window->xdg) wl_list_remove(&t->capture_commit.link);
    wlr_scene_node_destroy(&t->capture_scene->tree.node); /* destroys the source with its node */
    t->capture_tree = NULL;
    t->capture_clip = (struct wlr_box){0};
    if (t->capture) capture_gone(&t->capture_destroy, NULL);
    t->capture_scene = NULL;
}

static bool make_capture(struct Toplevel *t) {
    struct Window *w = t->window;
    struct Desktop *d = w->desktop;
    if (t->capture) return true;
    if (!t->capture_scene) {
        t->capture_scene = wlr_scene_create();
        if (!t->capture_scene) return false;
        struct wlr_scene_tree *tree = w->xdg ? wlr_scene_xdg_surface_create(&t->capture_scene->tree, w->xdg->base)
                                             : wlr_scene_subsurface_tree_create(&t->capture_scene->tree, w->x11->surface);
        if (!tree) {
            wlr_scene_node_destroy(&t->capture_scene->tree.node);
            t->capture_scene = NULL;
            return false;
        }
        t->capture_tree = tree;
        if (w->xdg) {
            watch(&w->xdg->base->surface->events.commit, &t->capture_commit, capture_committed);
            clip_capture(t);
        }
    }
    t->capture = wlr_ext_image_capture_source_v1_create_with_scene_node(&t->capture_scene->tree.node,
        wl_display_get_event_loop(d->display), d->allocator, d->renderer);
    if (!t->capture) return false;
    watch(&t->capture->events.destroy, &t->capture_destroy, capture_gone);
    struct wlr_scene_output *scene_output;
    wl_list_for_each(scene_output, &t->capture_scene->outputs, link) {
        t->capture_output = scene_output->output;
        watch(&scene_output->output->events.needs_frame, &t->capture_needs_frame, capture_needs_frame);
        break;
    }
    return true;
}

static void capture_requested(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *request = data;
    struct Toplevel *t = request->toplevel_handle ? request->toplevel_handle->data : NULL;
    if (!t || !share.desktop || share.desktop->locked) return; /* the client gets an inert source */
    if (!make_capture(t)) {
        wlr_log(WLR_ERROR, "Stillo: could not capture window \"%s\"", title_of(t->window));
        return;
    }
    wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(request, t->capture);
}

void fg_wl_toplevels_init(struct Desktop *d) {
    d->toplevel_manager = wlr_foreign_toplevel_manager_v1_create(d->display);
    share.desktop = d;
    share.list = wlr_ext_foreign_toplevel_list_v1_create(d->display, 1);
    wlr_ext_image_copy_capture_manager_v1_create(d->display, 1);
    wlr_ext_output_image_capture_source_manager_v1_create(d->display, 1);
    share.sources = wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(d->display, 1);
    if (share.sources) watch(&share.sources->events.new_request, &share.new_request, capture_requested);
}

void fg_wl_toplevels_finish(void) {
    if (share.sources) wl_list_remove(&share.new_request.link);
    share.sources = NULL;
    share.desktop = NULL;
}

/* The renderer was replaced (GPU reset): window captures made with the old one must go. Sharing apps
 * see the stream end and can share again. */
void fg_wl_toplevels_renderer_changed(struct Desktop *d) {
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w->toplevel) drop_capture(w->toplevel);
    }
}

const char *fg_wl_toplevel_profile(struct Window *w) {
    return w->toplevel && w->toplevel->profile[0] ? w->toplevel->profile : NULL;
}

void fg_wl_toplevel_map(struct Window *w) {
    struct Desktop *d = w->desktop;
    static uint64_t maps;
    if (!w->opened) w->opened = ++maps;
    if (w->toplevel || !d->toplevel_manager || (w->x11 && w->x11->override_redirect)) return;
    struct Toplevel *t = calloc(1, sizeof(*t));
    if (!t) return;
    t->handle = wlr_foreign_toplevel_handle_v1_create(d->toplevel_manager);
    if (!t->handle) { free(t); return; }
    t->window = w;
    w->toplevel = t;
    read_profile(t);
    if (share.list) {
        struct wlr_ext_foreign_toplevel_handle_v1_state state = {title_of(w), app_of(w)};
        t->ext = wlr_ext_foreign_toplevel_handle_v1_create(share.list, &state);
        if (t->ext) t->ext->data = t;
    }
    watch(&t->handle->events.request_activate, &t->activate, request_activate);
    watch(&t->handle->events.request_close, &t->close, request_close);
    watch(&t->handle->events.request_minimize, &t->minimize, request_minimize);
    watch(&t->handle->events.set_rectangle, &t->rectangle, set_rectangle);
    if (w->xdg) {
        watch(&w->xdg->events.set_title, &t->title, names_changed);
        watch(&w->xdg->events.set_app_id, &t->app_id, app_changed);
    } else {
        watch(&w->x11->events.set_title, &t->title, names_changed);
        watch(&w->x11->events.set_class, &t->app_id, app_changed);
    }
    fg_wl_toplevel_sync(w);
}

void fg_wl_toplevel_unmap(struct Window *w) {
    struct Toplevel *t = w->toplevel;
    if (!t) return;
    w->toplevel = NULL;
    forget_icon(t);
    drop_capture(t);
    if (t->ext) wlr_ext_foreign_toplevel_handle_v1_destroy(t->ext);
    wl_list_remove(&t->activate.link);
    wl_list_remove(&t->close.link);
    wl_list_remove(&t->minimize.link);
    wl_list_remove(&t->rectangle.link);
    wl_list_remove(&t->title.link);
    wl_list_remove(&t->app_id.link);
    wlr_foreign_toplevel_handle_v1_destroy(t->handle);
    free(t);
}

void fg_wl_toplevel_sync(struct Window *w) {
    struct Toplevel *t = w->toplevel;
    if (!t) return;
    struct Desktop *d = w->desktop;
    wlr_foreign_toplevel_handle_v1_set_title(t->handle, title_of(w));
    publish_app_id(t);
    if (t->ext && (g_strcmp0(t->ext->title, title_of(w)) || g_strcmp0(t->ext->app_id, app_of(w)))) {
        struct wlr_ext_foreign_toplevel_handle_v1_state state = {title_of(w), app_of(w)};
        wlr_ext_foreign_toplevel_handle_v1_update_state(t->ext, &state);
    }
    bool fullscreen = w->xdg ? w->xdg->current.fullscreen : w->x11->fullscreen;
    bool maximized = w->xdg ? w->xdg->current.maximized : (w->x11->maximized_horz && w->x11->maximized_vert);
    wlr_foreign_toplevel_handle_v1_set_minimized(t->handle, w->minimized);
    wlr_foreign_toplevel_handle_v1_set_activated(t->handle, d->focused == w);
    wlr_foreign_toplevel_handle_v1_set_maximized(t->handle, maximized);
    wlr_foreign_toplevel_handle_v1_set_fullscreen(t->handle, fullscreen);
    FgRect box = fg_wl_geometry(w);
    struct wlr_output *output = wlr_output_layout_output_at(d->layout, box.x + box.width / 2.,
                                                            box.y + box.height / 2.);
    if (!output) output = wlr_output_layout_output_at(d->layout, box.x + 1, box.y + 1);
    if (output != t->output) {
        if (t->output) wlr_foreign_toplevel_handle_v1_output_leave(t->handle, t->output);
        if (output) wlr_foreign_toplevel_handle_v1_output_enter(t->handle, output);
        t->output = output;
    }
}

void fg_wl_toplevel_output_gone(struct Desktop *d, struct wlr_output *output) {
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w->toplevel && w->toplevel->output == output) w->toplevel->output = NULL;
    }
}

bool fg_wl_toplevel_icon(struct Window *w, FgRect *out) {
    struct Toplevel *t = w->toplevel;
    if (!t || !t->icon_surface) return false;
    struct wlr_layer_surface_v1 *layer = wlr_layer_surface_v1_try_from_wlr_surface(t->icon_surface);
    struct wlr_scene_tree *tree = layer ? layer->data : NULL;
    int x, y;
    if (!tree || !layer->surface->mapped || !wlr_scene_node_coords(&tree->node, &x, &y)) return false;
    *out = (FgRect){x + t->icon.x, y + t->icon.y, t->icon.width, t->icon.height};
    return true;
}
