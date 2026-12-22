#include "motion.h"
#include <glib.h>
#include <math.h>
#include <wlr/util/log.h>

/* Each workspace owns a subtree for ordinary windows and one for fullscreen windows.
 * Disabling a subtree hides its windows from output and from pointer hit testing. */
void fg_wl_workspaces_init(struct Desktop *d) {
    fg_workspaces_init(&d->ws, fg_workspace_count_setting());
    for (int i = 0; i < FG_WORKSPACES_MAX; ++i) {
        d->workspace_windows[i] = wlr_scene_tree_create(d->windows);
        d->workspace_fullscreen[i] = wlr_scene_tree_create(d->fullscreen);
        wlr_scene_node_set_enabled(&d->workspace_windows[i]->node, i == 0);
        wlr_scene_node_set_enabled(&d->workspace_fullscreen[i]->node, i == 0);
    }
    d->snap_preview = wlr_scene_tree_create(d->windows);
    wlr_scene_node_set_enabled(&d->snap_preview->node, false);
}

static bool managed(struct Window *w) {
    return !(w->x11 && w->x11->override_redirect);
}

bool fg_wl_on_workspace(struct Window *w) {
    return !managed(w) || fg_workspace_shows(&w->desktop->ws, w->workspace);
}

struct wlr_scene_tree *fg_wl_window_layer(struct Window *w, bool fullscreen) {
    struct Desktop *d = w->desktop;
    if (!managed(w)) return d->windows;
    if (w->pip && !fullscreen) return d->pinned;
    unsigned ws = w->workspace < FG_WORKSPACES_MAX ? w->workspace : d->ws.current;
    return fullscreen ? d->workspace_fullscreen[ws] : d->workspace_windows[ws];
}

static void show_current(struct Desktop *d) {
    for (unsigned i = 0; i < FG_WORKSPACES_MAX; ++i) {
        wlr_scene_node_set_position(&d->workspace_windows[i]->node, 0, 0);
        wlr_scene_node_set_position(&d->workspace_fullscreen[i]->node, 0, 0);
        wlr_scene_node_set_enabled(&d->workspace_windows[i]->node, i == d->ws.current);
        wlr_scene_node_set_enabled(&d->workspace_fullscreen[i]->node, i == d->ws.current);
    }
}

void fg_wl_workspace_slide(struct Desktop *d, unsigned from, double offset, int width) {
    if (offset == 0.) {
        show_current(d);
        return;
    }
    for (unsigned i = 0; i < FG_WORKSPACES_MAX; ++i) {
        double place = (double)i - (double)from - offset; /* in workspace widths from the visible one */
        bool shown = i < d->ws.count && place > -1. && place < 1.;
        int x = (int)lround(place * width);
        wlr_scene_node_set_position(&d->workspace_windows[i]->node, x, 0);
        wlr_scene_node_set_position(&d->workspace_fullscreen[i]->node, x, 0);
        wlr_scene_node_set_enabled(&d->workspace_windows[i]->node, shown);
        wlr_scene_node_set_enabled(&d->workspace_fullscreen[i]->node, shown);
    }
}

static void leave_pointer(struct Desktop *d) {
    struct wlr_surface *pointer = d->seat->pointer_state.focused_surface;
    if (!pointer) return;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w->mapped && !fg_wl_on_workspace(w) && wlr_surface_get_root_surface(pointer) == fg_wl_surface(w)) {
            wlr_seat_pointer_notify_clear_focus(d->seat);
            return;
        }
    }
}

void fg_wl_switch_workspace(struct Desktop *d, unsigned target) {
    target = fg_workspace_clamp(&d->ws, target);
    if (d->locked || target == FG_WORKSPACE_ALL || target == d->ws.current) return;
    fg_wl_gestures_cancel(d);
    fg_wl_motion_cancel_all(d);
    d->drag = NULL;
    fg_wl_snap_preview(d, FG_ZONE_NONE, 0, 0, NULL);
    d->ws.current = target;
    wlr_log(WLR_INFO, "Stillo workspace %u of %u", target + 1, d->ws.count);
    show_current(d);
    leave_pointer(d);
    struct Window *remembered = fg_workspace_recall(&d->ws, target);
    if (d->focused && !fg_wl_on_workspace(d->focused)) {
        /* Clear the focus before deactivating: the top bar and dock read the published state, and a window
         * deactivated while it is still d->focused stays "activated" there. */
        struct Window *left = d->focused;
        d->focused = NULL;
        fg_wl_activate(left, false);
    }
    if (remembered && fg_wl_shown(remembered) && fg_wl_on_workspace(remembered))
        fg_wl_focus(d, remembered);
    else fg_wl_refocus(d);
}

void fg_wl_move_to_workspace(struct Window *w, unsigned target) {
    struct Desktop *d = w->desktop;
    target = fg_workspace_clamp(&d->ws, target);
    if (!managed(w) || w->pip || target == FG_WORKSPACE_ALL || target == w->workspace) return;
    fg_wl_motion_cancel(w);
    if (w->aside) {
        fg_wl_aside_forget(w);
        wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
    }
    if (d->drag == w) d->drag = NULL;
    fg_workspace_forget(&d->ws, w);
    w->workspace = target;
    wlr_log(WLR_INFO, "Stillo moved %s to workspace %u", w->xdg ? (w->xdg->app_id ? w->xdg->app_id : "window") :
            (w->x11->class ? w->x11->class : "X11 window"), target + 1);
    bool fullscreen = w->tree->node.parent && w->tree->node.parent->node.parent == d->fullscreen;
    wlr_scene_node_reparent(&w->tree->node, fg_wl_window_layer(w, fullscreen));
    if (!fg_wl_on_workspace(w)) {
        fg_workspace_remember(&d->ws, target, w);
        leave_pointer(d);
        if (d->focused == w) {
            d->focused = NULL; /* first, so the published state drops "activated" (see above) */
            fg_wl_activate(w, false);
            fg_wl_refocus(d);
        }
    }
}

void fg_wl_sync_workspace_count(struct Desktop *d) {
    unsigned count = fg_workspace_count_setting();
    if (count == d->ws.count) return;
    unsigned current = d->ws.current;
    void *memory[FG_WORKSPACES_MAX];
    for (int i = 0; i < FG_WORKSPACES_MAX; ++i) memory[i] = d->ws.focus[i];
    fg_workspaces_init(&d->ws, count);
    for (unsigned i = 0; i < d->ws.count; ++i) d->ws.focus[i] = memory[i];
    d->ws.current = current;
    struct Window *w;
    wl_list_for_each(w, &d->views, link)
        if (managed(w) && w->workspace != FG_WORKSPACE_ALL && w->workspace >= d->ws.count)
            fg_wl_move_to_workspace(w, d->ws.count - 1);
    if (current >= d->ws.count) {
        d->ws.current = current;
        fg_wl_switch_workspace(d, d->ws.count - 1);
    }
}

unsigned fg_wl_shared_edges(struct Desktop *d, double x, double y) {
    FgRect area = fg_wl_area(d, x, y, false), outputs[16];
    int count = 0;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        if (count == 16) break;
        struct wlr_box box;
        wlr_output_layout_get_box(d->layout, lo->output, &box);
        outputs[count++] = (FgRect){box.x, box.y, box.width, box.height};
    }
    return fg_shared_edges(area, outputs, count);
}

/* An outline and a light wash beneath the dragged window show where it will land. */
void fg_wl_snap_preview(struct Desktop *d, FgZone zone, double x, double y, struct Window *above) {
    if (!d->snap_preview) return;
    if (zone == FG_ZONE_NONE || !above) {
        d->preview_zone = FG_ZONE_NONE;
        wlr_scene_node_set_enabled(&d->snap_preview->node, false);
        return;
    }
    FgRect r = fg_zone_rect(fg_wl_area(d, x, y, true), zone);
    if (zone == d->preview_zone && d->snap_preview->node.enabled &&
        d->snap_preview->node.x == r.x + 6 && d->snap_preview->node.y == r.y + 6) return;
    d->preview_zone = zone;
    struct wlr_scene_node *child, *next;
    wl_list_for_each_safe(child, next, &d->snap_preview->children, link) wlr_scene_node_destroy(child);
    /* The theme accent, premultiplied. */
    bool light;
    const FgPalette *colors = fg_wl_colors(&light);
    double accent[3];
    fg_rgb_parts(fg_palette_rgb(colors, !light, FG_TONE_ACCENT), accent);
    float edge[4] = {[3] = 0.9f}, wash[4] = {[3] = 0.18f};
    for (int i = 0; i < 3; i++) {
        edge[i] = (float)accent[i] * edge[3];
        wash[i] = (float)accent[i] * wash[3];
    }
    int w = MAX(12, r.width - 12), h = MAX(12, r.height - 12), t = 4;
    wlr_scene_rect_create(d->snap_preview, w, h, wash);
    struct wlr_scene_rect *lines[] = {
        wlr_scene_rect_create(d->snap_preview, w, t, edge), wlr_scene_rect_create(d->snap_preview, w, t, edge),
        wlr_scene_rect_create(d->snap_preview, t, h, edge), wlr_scene_rect_create(d->snap_preview, t, h, edge)};
    if (lines[1]) wlr_scene_node_set_position(&lines[1]->node, 0, h - t);
    if (lines[3]) wlr_scene_node_set_position(&lines[3]->node, w - t, 0);
    wlr_scene_node_set_position(&d->snap_preview->node, r.x + 6, r.y + 6);
    /* Stack the preview just below the dragged window, above its other windows. */
    wlr_scene_node_reparent(&d->snap_preview->node, above->tree->node.parent);
    wlr_scene_node_place_below(&d->snap_preview->node, &above->tree->node);
    wlr_scene_node_set_enabled(&d->snap_preview->node, true);
}
