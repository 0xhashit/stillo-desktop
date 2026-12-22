#define _POSIX_C_SOURCE 200809L
#include "motion.h"
#include <glib.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/util/transform.h>

enum { ROUND_MAX = 24 };

struct Piece {
    struct wlr_scene_buffer *buffer;
    struct wlr_box box;
    struct wlr_fbox src; /* the buffer's source box for the whole piece */
    bool plain;          /* untransformed: its corners can be rounded */
    /* The client's acquire point for the buffer (explicit sync), which the row strips wait for too. */
    struct wlr_drm_syncobj_timeline *wait_timeline;
    uint64_t wait_point;
    /* Rounded placement: one node per pixel row of the top and bottom bands, sharing the buffer. */
    struct wlr_scene_buffer *rows[2 * ROUND_MAX];
};

struct Snapshot {
    struct wlr_scene_tree *tree;
    GArray *pieces;
    struct wlr_box crop;
    uint64_t signature;
};

struct Scan {
    struct timespec now;
    bool send_frame;
    uint64_t signature;
};

struct WindowMotion {
    struct Snapshot *image;
    FgRect from, to, current;
    float from_alpha, to_alpha, alpha;
    int64_t start, duration;
};

struct Snapshot *fg_wl_snapshot_new(struct wlr_scene_tree *parent) {
    struct Snapshot *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->tree = wlr_scene_tree_create(parent);
    if (!s->tree) {
        free(s);
        return NULL;
    }
    s->pieces = g_array_new(FALSE, FALSE, sizeof(struct Piece));
    return s;
}

static void drop_pieces(struct Snapshot *s) {
    for (guint i = 0; i < s->pieces->len; ++i) {
        struct Piece *piece = &g_array_index(s->pieces, struct Piece, i);
        for (int r = 0; r < 2 * ROUND_MAX; ++r)
            if (piece->rows[r])
                wlr_scene_node_destroy(&piece->rows[r]->node);
        wlr_scene_node_destroy(&piece->buffer->node);
        wlr_drm_syncobj_timeline_unref(piece->wait_timeline);
    }
    g_array_set_size(s->pieces, 0);
}

void fg_wl_snapshot_destroy(struct Snapshot *s) {
    if (!s)
        return;
    drop_pieces(s);
    wlr_scene_node_destroy(&s->tree->node);
    g_array_unref(s->pieces);
    free(s);
}

static void scan(struct wlr_surface *surface, int x, int y, void *data) {
    struct Scan *s = data;
    if (!surface->buffer)
        return;
    s->signature = (s->signature ^ (uintptr_t)surface ^ surface->current.seq) * UINT64_C(1099511628211);
    s->signature = (s->signature ^ (uint32_t)x ^ ((uint64_t)(uint32_t)y << 32)) * UINT64_C(1099511628211);
    if (s->send_frame)
        wlr_surface_send_frame_done(surface, &s->now);
}

static void copy_piece(struct wlr_surface *surface, int x, int y, void *data) {
    struct Snapshot *s = data;
    struct wlr_surface_state *state = &surface->current;
    struct wlr_box extent = {x, y, state->width, state->height}, box;
    if (!surface->buffer || !wlr_box_intersection(&box, &extent, &s->crop))
        return;
    struct wlr_fbox src;
    wlr_surface_get_buffer_source_box(surface, &src);
    int bw = state->buffer_width, bh = state->buffer_height;
    enum wl_output_transform transform = state->transform;
    wlr_fbox_transform(&src, &src, transform, bw, bh);
    src.x += (box.x - x) * src.width / extent.width;
    src.y += (box.y - y) * src.height / extent.height;
    src.width *= box.width / (double)extent.width;
    src.height *= box.height / (double)extent.height;
    wlr_fbox_transform(&src, &src, wlr_output_transform_invert(transform), transform % 2 ? bh : bw,
                       transform % 2 ? bw : bh);
    struct wlr_scene_buffer *buffer = fg_wl_surface_buffer_node(s->tree, surface);
    if (!buffer)
        return;
    wlr_scene_buffer_set_transform(buffer, transform);
    wlr_scene_buffer_set_source_box(buffer, &src);
    box.x -= s->crop.x;
    box.y -= s->crop.y;
    struct Piece piece = {buffer, box, src, transform == WL_OUTPUT_TRANSFORM_NORMAL, NULL, 0, {0}};
    struct wlr_linux_drm_syncobj_surface_v1_state *sync = wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if (sync && sync->acquire_timeline) {
        piece.wait_timeline = wlr_drm_syncobj_timeline_ref(sync->acquire_timeline);
        piece.wait_point = sync->acquire_point;
    }
    g_array_append_val(s->pieces, piece);
}

bool fg_wl_snapshot_update(struct Snapshot *s, struct wlr_surface *surface, struct wlr_box crop,
                           bool send_frame) {
    if (!s || !surface || wlr_box_empty(&crop))
        return false;
    struct Scan sample = {.signature = UINT64_C(1469598103934665603), .send_frame = send_frame};
    clock_gettime(CLOCK_MONOTONIC, &sample.now);
    wlr_surface_for_each_surface(surface, scan, &sample);
    if (sample.signature == s->signature && wlr_box_equal(&crop, &s->crop))
        return false;
    drop_pieces(s);
    s->signature = sample.signature;
    s->crop = crop;
    wlr_surface_for_each_surface(surface, copy_piece, s);
    return true;
}

/* Shows the part [x0,x1)x[y0,y1) (destination pixels) of a piece whose whole destination is the box b. */
static void show_part(struct wlr_scene_buffer *node, const struct Piece *piece, FgRect b, int x0, int y0, int x1,
                      int y1, float opacity) {
    if (x1 <= x0 || y1 <= y0) {
        wlr_scene_node_set_enabled(&node->node, false);
        return;
    }
    double sx = piece->src.width / MAX(1, b.width), sy = piece->src.height / MAX(1, b.height);
    struct wlr_fbox src = {piece->src.x + (x0 - b.x) * sx, piece->src.y + (y0 - b.y) * sy, (x1 - x0) * sx,
                           (y1 - y0) * sy};
    wlr_scene_node_set_enabled(&node->node, true);
    wlr_scene_node_set_position(&node->node, x0, y0);
    wlr_scene_buffer_set_source_box(node, &src);
    wlr_scene_buffer_set_dest_size(node, x1 - x0, y1 - y0);
    wlr_scene_buffer_set_opacity(node, opacity);
}

void fg_wl_snapshot_place_rounded(struct Snapshot *s, FgRect r, float opacity, int radius) {
    if (!s)
        return;
    radius = CLAMP(radius, 0, MIN(ROUND_MAX, MIN(r.width, r.height) / 2));
    wlr_scene_node_set_position(&s->tree->node, r.x, r.y);
    for (guint i = 0; i < s->pieces->len; ++i) {
        struct Piece *piece = &g_array_index(s->pieces, struct Piece, i);
        struct wlr_box b = piece->box;
        int x = (int64_t)b.x * r.width / s->crop.width, y = (int64_t)b.y * r.height / s->crop.height;
        int right = (int64_t)(b.x + b.width) * r.width / s->crop.width;
        int bottom = (int64_t)(b.y + b.height) * r.height / s->crop.height;
        right = MAX(right, x + 1);
        bottom = MAX(bottom, y + 1);
        bool round = radius > 0 && piece->plain && piece->src.width > 0 && piece->src.height > 0 &&
                     (y < radius || bottom > r.height - radius);
        if (!round) {
            for (int k = 0; k < 2 * ROUND_MAX; ++k)
                if (piece->rows[k])
                    wlr_scene_node_set_enabled(&piece->rows[k]->node, false);
            wlr_scene_node_set_enabled(&piece->buffer->node, true);
            if (piece->plain && piece->src.width > 0)
                wlr_scene_buffer_set_source_box(piece->buffer, &piece->src);
            wlr_scene_node_set_position(&piece->buffer->node, x, y);
            wlr_scene_buffer_set_dest_size(piece->buffer, right - x, bottom - y);
            wlr_scene_buffer_set_opacity(piece->buffer, opacity);
            continue;
        }
        FgRect whole = {x, y, right - x, bottom - y};
        /* The middle band keeps the piece's own node; each row of the top and bottom bands is inset to
         * follow a circle of the given radius. */
        show_part(piece->buffer, piece, whole, x, MAX(y, radius), right, MIN(bottom, r.height - radius), opacity);
        for (int k = 0; k < 2 * ROUND_MAX; ++k) {
            int j = k % ROUND_MAX;
            if (j >= radius) {
                if (piece->rows[k])
                    wlr_scene_node_set_enabled(&piece->rows[k]->node, false);
                continue;
            }
            int row = k < ROUND_MAX ? j : r.height - 1 - j;
            double dy = radius - j - 0.5;
            int inset = (int)(radius - sqrt(MAX(0., (double)radius * radius - dy * dy)) + 0.5);
            int x0 = MAX(x, inset), x1 = MIN(right, r.width - inset);
            if (row < y || row >= bottom || x1 <= x0) {
                if (piece->rows[k])
                    wlr_scene_node_set_enabled(&piece->rows[k]->node, false);
                continue;
            }
            if (!piece->rows[k]) {
                piece->rows[k] = wlr_scene_buffer_create(s->tree, NULL);
                if (!piece->rows[k])
                    continue;
                wlr_scene_buffer_set_buffer_with_options(piece->rows[k], piece->buffer->buffer,
                    &(struct wlr_scene_buffer_set_buffer_options){.wait_timeline = piece->wait_timeline,
                                                                  .wait_point = piece->wait_point});
            }
            show_part(piece->rows[k], piece, whole, x0, row, x1, row + 1, opacity);
        }
    }
}

void fg_wl_snapshot_place(struct Snapshot *s, FgRect r, float opacity) {
    fg_wl_snapshot_place_rounded(s, r, opacity, 0);
}

struct wlr_box fg_wl_window_crop(struct Window *w) {
    struct wlr_surface *s = fg_wl_surface(w);
    struct wlr_box crop = {0, 0, s ? MAX(1, s->current.width) : 1, s ? MAX(1, s->current.height) : 1};
    if (w->xdg) {
        struct wlr_box geometry = w->xdg->base->geometry;
        if (!wlr_box_empty(&geometry))
            crop = geometry;
    }
    /* Our title bar sits above an X11 app: leave its band empty so the image keeps the frame's proportions. */
    crop.y -= w->bar;
    crop.height += w->bar;
    return crop;
}

FgRect fg_wl_dock_target(struct Window *w) {
    FgRect home = fg_wl_geometry(w), icon;
    FgRect area = fg_wl_area(w->desktop, home.x + home.width / 2, home.y + home.height / 2, false);
    int x = area.x + area.width / 2, y = area.y + area.height - 30;
    bool found = fg_wl_toplevel_icon(w, &icon);
    if (found) {
        // The dock reports where the app's icon is, so a minimized window shrinks into it.
        x = icon.x + icon.width / 2;
        y = icon.y + icon.height / 2;
    }
    struct Panel *p;
    if (!found) wl_list_for_each(p, &w->desktop->panels, link) {
        if (!p->mapped || strcmp(p->surface->namespace, "stillo-dock") != 0)
            continue;
        int px, py;
        if (!wlr_scene_node_coords(&p->scene->tree->node, &px, &py))
            continue;
        px += p->surface->surface->current.width / 2;
        py += p->surface->surface->current.height / 2;
        if (px >= area.x && px < area.x + area.width && py >= area.y && py < area.y + area.height) {
            x = px;
            y = py;
            break;
        }
    }
    int height = CLAMP((int64_t)36 * home.height / MAX(1, home.width), 5, 40);
    return (FgRect){x - 18, y - height / 2, 36, height};
}

FgRect fg_wl_interpolate(FgRect a, FgRect b, double t) {
    return (FgRect){a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, MAX(1, a.width + (b.width - a.width) * t),
                    MAX(1, a.height + (b.height - a.height) * t)};
}

void fg_wl_request_frames(struct Desktop *d) {
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) if (m->output->enabled) wlr_output_schedule_frame(m->output);
}

void fg_wl_motion_cancel(struct Window *w) {
    fg_wl_aside_settle(w);
    if (!w->motion)
        return;
    fg_wl_snapshot_destroy(w->motion->image);
    free(w->motion);
    w->motion = NULL;
    wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
}

void fg_wl_motion_cancel_all(struct Desktop *d) {
    struct Window *w;
    wl_list_for_each(w, &d->views, link) fg_wl_motion_cancel(w);
}

void fg_wl_motion_start(struct Window *w, bool opening) {
    FgRect home = fg_wl_geometry(w), dock = fg_wl_dock_target(w);
    FgRect from = w->minimized ? home : dock;
    float from_alpha = w->minimized ? 1.f : .16f;
    if (opening) {
        from = (FgRect){home.x + home.width / 45, home.y + home.height / 45 + 8,
                        MAX(1, home.width - 2 * home.width / 45), MAX(1, home.height - 2 * home.height / 45)};
        from_alpha = .35f;
    }
    if (w->motion) {
        from = w->motion->current;
        from_alpha = w->motion->alpha;
    }
    fg_wl_motion_cancel(w);
    wlr_scene_node_set_enabled(&w->tree->node, fg_wl_shown(w));
    if (w->desktop->locked || w->desktop->overview || !w->mapped || !fg_motion_enabled())
        return;
    struct WindowMotion *m = calloc(1, sizeof(*m));
    if (!m)
        return;
    m->image = fg_wl_snapshot_new(w->tree->node.parent);
    if (!m->image) {
        free(m);
        return;
    }
    if (!fg_wl_snapshot_update(m->image, fg_wl_surface(w), fg_wl_window_crop(w), false)) {
        fg_wl_snapshot_destroy(m->image);
        free(m);
        return;
    }
    m->from = m->current = from;
    m->to = w->minimized ? dock : home;
    m->from_alpha = m->alpha = from_alpha;
    m->to_alpha = w->minimized ? .12f : 1.f;
    m->start = g_get_monotonic_time();
    m->duration = opening ? 155000 : 235000;
    w->motion = m;
    wlr_scene_node_set_enabled(&w->tree->node, false);
    fg_wl_snapshot_place(m->image, from, from_alpha);
    fg_wl_request_frames(w->desktop);
}

bool fg_wl_motion_frame(struct Desktop *d, int64_t now) {
    bool active = fg_wl_overview_frame(d, now);
    active |= fg_wl_gestures_frame(d, now);
    active |= fg_wl_switcher_frame(d, now);
    active |= fg_wl_aside_frame(d, now);
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        struct WindowMotion *m = w->motion;
        if (!m)
            continue;
        double t = CLAMP((now - m->start) / (double)m->duration, 0., 1.);
        if (t >= 1.) {
            fg_wl_motion_cancel(w);
            continue;
        }
        double eased = t * t * (3. - 2. * t);
        m->current = fg_wl_interpolate(m->from, m->to, eased);
        m->alpha = m->from_alpha + (m->to_alpha - m->from_alpha) * eased;
        fg_wl_snapshot_place(m->image, m->current, m->alpha);
        active = true;
    }
    return active;
}
