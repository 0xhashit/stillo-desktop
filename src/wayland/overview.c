#define _POSIX_C_SOURCE 200809L
#include "motion.h"
#include "../core/gesture.h"
#include <math.h>
#include <gio/gio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <cairo.h>
#include <wlr/types/wlr_buffer.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

struct Tile {
    struct Window *window;
    struct wlr_scene_tree *tree;
    struct wlr_scene_buffer *shadow, *ring, *label, *close;
    struct Snapshot *image;
    int close_painted; /* 0 not yet, 1 plain, 2 lit */
    double painted_scale;
    char *title;
    int label_width, label_height, label_room, shadow_margin;
    bool label_marked, minimized;
    int painted_width, painted_height; /* the preview size the shadow and ring were painted for */
    struct wlr_box crop;
    double zoom;
    FgRect bounds, shown; /* the window preview at rest and as drawn now (no caption) */
};

struct PendingKey {
    struct wlr_keyboard_modifiers modifiers;
    uint32_t code, time;
};

enum { SCREENS_MAX = 8 };

/* The overview on one output: its backdrop, workspace strip and the previews of the windows on it. */
struct Screen {
    struct Overview *overview;
    struct wlr_output *wlr;
    bool primary; /* where Super was pressed: the search column and the library live here */
    struct wlr_scene_tree *tree, *cards;
    struct Tile *tiles;
    size_t count, columns;
    FgRect output, lane;
    struct wlr_scene_rect *shade;
    struct Snapshot *wallpaper;
    struct wlr_scene_buffer *blurred;
    double scale;
    struct wlr_scene_tree *strip;
    struct wlr_scene_buffer *thumbs[FG_WORKSPACES_MAX];
    FgRect thumb_bounds[FG_WORKSPACES_MAX];
    unsigned thumb_count;
    struct wlr_scene_buffer *add; /* the "+" after the desktops, while another desktop fits */
    FgRect add_bounds;
    FgRect base_lane;             /* the lane before the strip took its top */
    struct wlr_scene_rect *drop;  /* tints the lane while a window from another screen is dragged over it */
};

/* A preview held by the pointer: it follows the pointer once it has moved a few pixels, and lands on a
 * desktop thumbnail, the "+" or another screen. */
enum DropKind { DROP_NONE, DROP_WORKSPACE, DROP_ADD, DROP_SCREEN };
struct Drag {
    bool held, moving;
    size_t screen, index;
    struct Window *window;
    double x, y;   /* where the button went down */
    double fx, fy; /* where on the preview it was taken, as fractions */
    enum DropKind kind;
    size_t target_screen;
    unsigned target_workspace;
};

/* The overview opens on every output at once (as Mission Control does); the screen where it was asked for
 * gets the search column. Motion, selection and closing are shared. */
struct Overview {
    struct PendingKey pending[128];
    size_t pending_count;
    bool has_search;
    struct wl_event_source *timer;
    struct Screen screens[SCREENS_MAX];
    size_t screen_count, primary;
    size_t selected_screen, selected; /* the keyboard or pointer selection */
    bool marked, marked_by_pointer;   /* the selected preview shows its ring */
    float veil[4], fallback[4];
    bool blur;
    struct Window *chosen;
    struct Desktop *desktop;
    double progress;
    bool closing;
    FgWlStyle style;
    int title, icon; /* caption sizes, from Settings > Multitasking > Overview */
    int caption;     /* the room a caption takes under its preview */
    /* progress is drawn as is. A swipe sets it directly; otherwise it glides on a critically damped spring,
     * which keeps its speed when the direction reverses halfway (Super pressed twice, a released swipe). */
    bool direct, gliding;
    FgGlide glide;
    struct Drag drag;
    bool close_lit;              /* the pointer is on the marked preview's close button */
    struct wl_event_source *wait; /* a closed window that is still there after a moment */
    struct Window *closed;
};

static bool following; /* a swipe is opening the overview: no animation of its own, no search column yet */

/* Blurred wallpapers are cached between overviews, one per background surface; an entry is rebuilt when its
 * surface commits. */
static struct Backdrop {
    struct wlr_surface *surface;
    unsigned seq;
    int width, height;
    struct wlr_buffer *blurred;
    cairo_surface_t *thumb;
} backdrops[SCREENS_MAX];

/* PAD keeps room for the focus ring around a preview. */
enum { PAD = 12, LABEL_GAP = 10, LABEL_BELOW = 8, RADIUS = 12, RING_GAP = 3, STRIP_LABEL = 20 };
/* The close button sits on the preview's top-left corner, as in Mission Control; HIT is its round target. */
enum { CLOSE = 26, CLOSE_INSET = 5, CLOSE_HIT = 17 };

static int pixels(double value) {
    return (int)(value + 0.5);
}

static double fit(struct Tile *t, int width, int height, int caption) {
    return MIN(1., MIN(MAX(1, width - 2 * PAD) / (double)t->crop.width,
                       MAX(1, height - PAD - caption) / (double)t->crop.height));
}

static void layout_tiles(struct Screen *o) {
    FgRect a = o->lane;
    const int gap = CLAMP(MIN(a.width, a.height) / 28, 8, 24), caption = o->overview->caption;
    double best = -1;
    int count = (int)o->count;
    int columns = 1, cw = 1, ch = 1, gy = gap;
    for (int c = 1; c <= MIN(count, MAX(1, a.width / 60)); ++c) {
        int rows = (count + c - 1) / c;
        int row_gap = MIN(gap, a.height / (rows * 3));
        int width = MAX(1, (a.width - (c - 1) * gap) / c);
        int height = MAX(1, (a.height - (rows - 1) * row_gap) / rows);
        double score = 0;
        for (int i = 0; i < count; ++i) {
            struct Tile *t = &o->tiles[i];
            double zoom = fit(t, width, height, caption);
            score += zoom * zoom * t->crop.width * t->crop.height;
        }
        if (score > best) {
            best = score;
            columns = c;
            cw = width;
            ch = height;
            gy = row_gap;
        }
    }
    o->columns = columns;
    int y = 0;
    for (int first = 0; first < count; first += columns) {
        int end = MIN(first + columns, count), rw = 0, rh = 0;
        for (int i = first; i < end; ++i) {
            struct Tile *t = &o->tiles[i];
            t->zoom = fit(t, cw, ch, caption);
            t->bounds.width = MAX(1, pixels(t->crop.width * t->zoom));
            t->bounds.height = MAX(1, pixels(t->crop.height * t->zoom));
            rw += t->bounds.width + 2 * PAD + (i == first ? 0 : gap);
            rh = MAX(rh, t->bounds.height + PAD + caption);
        }
        int x = a.x + (a.width - rw) / 2;
        for (int i = first; i < end; ++i) {
            struct Tile *t = &o->tiles[i];
            /* Previews of one row share a baseline for their captions, as in Mission Control. */
            t->bounds.x = x + PAD;
            t->bounds.y = y + PAD + (rh - PAD - caption - t->bounds.height);
            x += t->bounds.width + 2 * PAD + gap;
        }
        y += rh + (end == count ? 0 : gy);
    }
    int top = a.y + (a.height - y) / 2;
    for (int i = 0; i < count; ++i) {
        struct Tile *t = &o->tiles[i];
        t->bounds.y += top;
    }
}

static void tint(struct wlr_scene_rect *rect, const float rgba[4], float amount) {
    float scaled[4];
    for (int i = 0; i < 4; ++i)
        scaled[i] = rgba[i] * amount;
    wlr_scene_rect_set_color(rect, scaled);
}

static const char *window_title(struct Window *w) {
    const char *label = w->xdg ? w->xdg->title : w->x11->title;
    if (!label || !*label)
        label = w->xdg ? w->xdg->app_id : w->x11->class;
    return label && *label ? label : "Window";
}

static const char *window_app(struct Window *w) {
    const char *id = w->xdg ? w->xdg->app_id : w->x11->class;
    if ((!id || !*id) && w->x11)
        id = w->x11->instance;
    return id ? id : "";
}

/* Repaints the parts of a preview that depend on its size, title, state or the mark. */
static void paint_tile(struct Screen *s, struct Tile *tile, bool marked) {
    struct Overview *o = s->overview;
    struct Window *w = tile->window;
    const char *title = window_title(w);
    int room = MAX(48, tile->bounds.width + 2 * PAD - 8);
    if (tile->painted_width != tile->bounds.width || tile->painted_height != tile->bounds.height) {
        tile->painted_width = tile->bounds.width;
        tile->painted_height = tile->bounds.height;
        tile->shadow_margin = fg_wl_shadow_paint(tile->shadow, tile->bounds.width, tile->bounds.height, RADIUS, o->style);
        fg_wl_ring_paint(tile->ring, tile->bounds.width, tile->bounds.height, s->scale, RADIUS, RING_GAP, o->style);
    }
    if (tile->label_room != room || tile->label_marked != marked || tile->minimized != w->minimized ||
        g_strcmp0(tile->title, title)) {
        g_free(tile->title);
        tile->title = g_strdup(title);
        tile->label_room = room;
        tile->label_marked = marked;
        tile->minimized = w->minimized;
        g_autofree char *clean = g_utf8_make_valid(title, -1);
        fg_wl_label_paint(tile->label, s->scale, clean, window_app(w), marked, w->minimized, room, o->title, o->icon,
                          o->style, &tile->label_width, &tile->label_height);
    }
}

static bool inside(FgRect r, FgRect area) {
    return r.x + r.width > area.x && r.x < area.x + area.width && r.y + r.height > area.y &&
           r.y < area.y + area.height;
}

static FgRect dragged_box(struct Overview *o, struct Tile *tile);

static void draw_screen(struct Screen *s) {
    struct Overview *o = s->overview;
    double t = CLAMP(o->progress, 0., 1.);
    if (s->drop)
        wlr_scene_node_set_enabled(&s->drop->node, o->drag.moving && o->drag.kind == DROP_SCREEN &&
                                                       o->drag.target_screen == (size_t)(s - o->screens));
    if (s->shade)
        tint(s->shade, s->blurred || s->wallpaper ? o->veil : o->fallback, t);
    if (s->blurred)
        wlr_scene_buffer_set_opacity(s->blurred, t);
    if (s->strip) {
        /* The workspace strip drops in from the top edge as the overview opens. */
        wlr_scene_node_set_position(&s->strip->node, 0, -pixels((1. - t) * 24));
        for (unsigned i = 0; i < s->thumb_count; ++i)
            if (s->thumbs[i])
                wlr_scene_buffer_set_opacity(s->thumbs[i], t * t);
        if (s->add)
            wlr_scene_buffer_set_opacity(s->add, t * t);
    }
    for (size_t i = 0; i < s->count; ++i) {
        struct Tile *tile = &s->tiles[i];
        if (!tile->image)
            continue;
        struct Window *w = tile->window;
        bool docked = w->minimized && !(o->closing && o->chosen == w);
        FgRect origin = docked ? fg_wl_dock_target(w) : fg_wl_geometry(w);
        if (!inside(origin, s->output))
            origin = (FgRect){s->lane.x + s->lane.width / 2, s->lane.y + s->lane.height / 2, 1, 1};
        bool dragged = o->drag.moving && o->drag.screen == (size_t)(s - o->screens) && o->drag.index == i;
        FgRect r = dragged ? dragged_box(o, tile) : fg_wl_interpolate(origin, tile->bounds, t);
        r.width = MAX(1, r.width);
        r.height = MAX(1, r.height);
        tile->shown = r;
        bool marked = (o->marked && o->selected_screen == (size_t)(s - o->screens) && o->selected == i && !o->closing &&
                       !o->drag.moving) || dragged;
        paint_tile(s, tile, marked);
        wlr_scene_node_set_position(&tile->tree->node, r.x - s->output.x, r.y - s->output.y);
        /* Window corners round off as they leave the desktop; maximized windows start square. */
        /* Over the strip a dragged preview lets the desktop under it show through. */
        bool over_strip = dragged && (o->drag.kind == DROP_WORKSPACE || o->drag.kind == DROP_ADD);
        fg_wl_snapshot_place_rounded(tile->image, (FgRect){0, 0, r.width, r.height}, docked ? t : over_strip ? .8 : 1.,
                                     pixels(RADIUS * MIN(1., 4. * t)));
        double kx = r.width / (double)MAX(1, tile->bounds.width), ky = r.height / (double)MAX(1, tile->bounds.height);
        int mx = pixels(tile->shadow_margin * kx), my = pixels(tile->shadow_margin * ky);
        wlr_scene_node_set_position(&tile->shadow->node, -mx, -my);
        wlr_scene_buffer_set_dest_size(tile->shadow, r.width + 2 * mx, r.height + 2 * my);
        wlr_scene_buffer_set_opacity(tile->shadow, t);
        int outset = fg_wl_ring_outset(o->style, RING_GAP);
        int ox = pixels(outset * kx), oy = pixels(outset * ky);
        wlr_scene_node_set_enabled(&tile->ring->node, marked);
        /* The close button shows on the preview the pointer or the keyboard marks. */
        bool closable = marked && !dragged && !o->closing && t > .5;
        wlr_scene_node_set_enabled(&tile->close->node, closable);
        if (closable) {
            int lit = o->close_lit ? 2 : 1;
            if (tile->close_painted != lit || tile->painted_scale != s->scale) {
                fg_wl_close_paint(tile->close, CLOSE, s->scale, lit == 2, o->style);
                tile->close_painted = lit;
                tile->painted_scale = s->scale;
            }
            wlr_scene_node_set_position(&tile->close->node, CLOSE_INSET - CLOSE / 2, CLOSE_INSET - CLOSE / 2);
            wlr_scene_buffer_set_opacity(tile->close, CLAMP(2. * t - 1., 0., 1.));
        }
        wlr_scene_node_set_position(&tile->ring->node, -ox, -oy);
        wlr_scene_buffer_set_dest_size(tile->ring, r.width + 2 * ox, r.height + 2 * oy);
        wlr_scene_buffer_set_opacity(tile->ring, t);
        /* The caption fades in over the second half of the motion, under the preview's center. */
        wlr_scene_node_set_position(&tile->label->node, (r.width - tile->label_width) / 2, r.height + LABEL_GAP);
        wlr_scene_buffer_set_dest_size(tile->label, tile->label_width, tile->label_height);
        double fade = dragged ? 0. : CLAMP(2. * t - 1., 0., 1.);
        wlr_scene_buffer_set_opacity(tile->label, fade);
        wlr_scene_node_set_enabled(&tile->label->node, fade > 0.01);
    }
}

static void draw_tiles(struct Overview *o) {
    for (size_t i = 0; i < o->screen_count; ++i)
        draw_screen(&o->screens[i]);
}

static int refresh(void *data) {
    struct Overview *o = data;
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        bool resized = false, repainted = false;
        for (size_t i = 0; i < s->count; ++i) {
            struct Tile *tile = &s->tiles[i];
            struct wlr_box crop = fg_wl_window_crop(tile->window);
            if (!wlr_box_equal(&crop, &tile->crop)) {
                tile->crop = crop;
                resized = true;
            }
            repainted |= fg_wl_snapshot_update(tile->image, fg_wl_surface(tile->window), crop, true);
        }
        if (resized)
            layout_tiles(s);
        if (resized || repainted)
            draw_screen(s);
    }
    wl_event_source_timer_update(o->timer, 80);
    return 0;
}

static void signal_search(const char *signal, GVariant *values) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus && g_dbus_connection_emit_signal(bus, NULL, "/org/stillo/Shell", "org.stillo.Shell", signal,
                                             values, NULL))
        g_dbus_connection_flush_sync(bus, NULL, NULL);
}

bool fg_wl_on_search(struct Desktop *d, struct wlr_surface *surface) {
    (void)d;
    if (!surface)
        return false;
    struct wlr_layer_surface_v1 *layer =
        wlr_layer_surface_v1_try_from_wlr_surface(wlr_surface_get_root_surface(surface));
    return layer && strcmp(layer->namespace, "stillo-overview-search") == 0;
}

static bool listed(struct Window *w) {
    return w->mapped && !(w->x11 && w->x11->override_redirect) && fg_wl_on_workspace(w);
}

/* The screen a window belongs to: the output holding the middle of its box, else the primary one. */
static struct Screen *home_of(struct Overview *o, struct Window *w) {
    FgRect g = fg_wl_geometry(w);
    double cx = g.x + g.width / 2., cy = g.y + g.height / 2.;
    for (size_t i = 0; i < o->screen_count; ++i) {
        FgRect a = o->screens[i].output;
        if (cx >= a.x && cy >= a.y && cx < a.x + a.width && cy < a.y + a.height)
            return &o->screens[i];
    }
    for (size_t i = 0; i < o->screen_count; ++i)
        if (inside(g, o->screens[i].output))
            return &o->screens[i];
    return &o->screens[o->primary];
}

static void clear_tiles(struct Screen *s) {
    for (size_t i = 0; i < s->count; ++i) {
        fg_wl_snapshot_destroy(s->tiles[i].image);
        g_free(s->tiles[i].title);
        if (s->tiles[i].tree)
            wlr_scene_node_destroy(&s->tiles[i].tree->node);
    }
    free(s->tiles);
    s->tiles = NULL;
    s->count = 0;
}

static bool populate(struct Overview *o) {
    size_t counts[SCREENS_MAX] = {0};
    struct Window *w;
    for (size_t k = 0; k < o->screen_count; ++k)
        clear_tiles(&o->screens[k]);
    o->selected_screen = o->primary;
    o->selected = 0;
    o->marked = o->marked_by_pointer = false;
    o->drag = (struct Drag){0};
    o->close_lit = false;
    wl_list_for_each(w, &o->desktop->views, link) {
        if (listed(w))
            ++counts[home_of(o, w) - o->screens];
    }
    for (size_t k = 0; k < o->screen_count; ++k) {
        if (counts[k] && !(o->screens[k].tiles = calloc(counts[k], sizeof(struct Tile))))
            return false;
    }
    wl_list_for_each(w, &o->desktop->views, link) {
        if (!listed(w))
            continue;
        struct Screen *s = home_of(o, w);
        struct Tile *t = &s->tiles[s->count++];
        t->window = w;
        t->tree = wlr_scene_tree_create(s->cards);
        if (!t->tree)
            return false;
        wlr_scene_node_lower_to_bottom(&t->tree->node);
        /* Stacking inside a preview: shadow, window, focus ring, caption, close button. */
        t->shadow = wlr_scene_buffer_create(t->tree, NULL);
        t->image = fg_wl_snapshot_new(t->tree);
        t->ring = wlr_scene_buffer_create(t->tree, NULL);
        t->label = wlr_scene_buffer_create(t->tree, NULL);
        t->close = wlr_scene_buffer_create(t->tree, NULL);
        if (!t->shadow || !t->image || !t->ring || !t->label || !t->close)
            return false;
        wlr_scene_node_set_enabled(&t->close->node, false);
    }
    return true;
}

static struct Backdrop *backdrop_of(struct wlr_surface *bg) {
    struct Backdrop *free_slot = NULL;
    for (size_t i = 0; i < SCREENS_MAX; ++i) {
        if (backdrops[i].surface == bg)
            return &backdrops[i];
        if (!free_slot && !backdrops[i].blurred)
            free_slot = &backdrops[i];
    }
    return free_slot ? free_slot : &backdrops[0];
}

static cairo_surface_t *wallpaper_thumb(struct Screen *s) {
    for (size_t i = 0; i < SCREENS_MAX; ++i)
        if (backdrops[i].blurred && backdrops[i].width == s->output.width &&
            backdrops[i].height == s->output.height && s->blurred &&
            wlr_scene_buffer_from_node(&s->blurred->node)->buffer == backdrops[i].blurred)
            return backdrops[i].thumb;
    return NULL;
}

static void paint_strip(struct Screen *s) {
    struct Overview *o = s->overview;
    struct Desktop *d = o->desktop;
    FgRect windows[32];
    cairo_surface_t *thumb = wallpaper_thumb(s);
    for (unsigned i = 0; i < s->thumb_count; ++i) {
        FgRect b = s->thumb_bounds[i];
        int thumb_h = MAX(1, b.height - STRIP_LABEL);
        double sx = (double)b.width / MAX(1, s->output.width), sy = (double)thumb_h / MAX(1, s->output.height);
        int count = 0;
        struct Window *w;
        wl_list_for_each_reverse(w, &d->views, link) {
            if (count == 32 || !w->mapped || w->minimized || w->workspace != i || (w->x11 && w->x11->override_redirect))
                continue;
            FgRect g = fg_wl_geometry(w);
            if (!inside(g, s->output))
                continue;
            windows[count++] = (FgRect){(int)((g.x - s->output.x) * sx), (int)((g.y - s->output.y) * sy),
                                        MAX(2, (int)(g.width * sx)), MAX(2, (int)(g.height * sy))};
        }
        char label[32];
        g_snprintf(label, sizeof(label), "Desktop %u", i + 1);
        unsigned flags = i == d->ws.current ? FG_WL_THUMB_CURRENT : 0;
        if (o->drag.moving && o->drag.kind == DROP_WORKSPACE && o->drag.target_workspace == i &&
            o->drag.target_screen == (size_t)(s - o->screens))
            flags |= FG_WL_THUMB_TARGET;
        fg_wl_workspace_paint(s->thumbs[i], b.width, b.height, s->scale, label, windows, count, flags, thumb, o->style);
        wlr_scene_buffer_set_dest_size(s->thumbs[i], b.width, b.height);
        wlr_scene_node_set_position(&s->thumbs[i]->node, b.x - s->output.x, b.y - s->output.y);
    }
    if (s->add) {
        FgRect b = s->add_bounds;
        fg_wl_add_paint(s->add, b.width, b.height, s->scale,
                        o->drag.moving && o->drag.kind == DROP_ADD && o->drag.target_screen == (size_t)(s - o->screens),
                        o->style);
        wlr_scene_buffer_set_dest_size(s->add, b.width, b.height);
        wlr_scene_node_set_position(&s->add->node, b.x - s->output.x, b.y - s->output.y);
    }
}

/* The workspace strip: every desktop, then a "+" while another one fits. */
static void build_strip(struct Screen *s) {
    struct Desktop *d = s->overview->desktop;
    if (s->strip)
        wlr_scene_node_destroy(&s->strip->node);
    s->strip = NULL;
    s->add = NULL;
    memset(s->thumbs, 0, sizeof(s->thumbs));
    s->lane = s->base_lane;
    s->thumb_count = d->ws.count;
    bool add = d->ws.count < FG_WORKSPACES_MAX;
    s->strip = wlr_scene_tree_create(s->tree);
    if (!s->strip) {
        s->thumb_count = 0;
        return;
    }
    int places = (int)s->thumb_count + add;
    const int gap = 16;
    int th = CLAMP(s->output.height / 10, 44, 96);
    int tw = MAX(1, th * s->output.width / MAX(1, s->output.height));
    int total = places * tw + (places - 1) * gap;
    if (total > s->lane.width) {
        tw = MAX(24, (s->lane.width - (places - 1) * gap) / places);
        th = MAX(16, tw * s->output.height / MAX(1, s->output.width));
        total = places * tw + (places - 1) * gap;
    }
    int x = s->lane.x + (s->lane.width - total) / 2;
    for (unsigned i = 0; i < s->thumb_count; ++i) {
        s->thumbs[i] = wlr_scene_buffer_create(s->strip, NULL);
        s->thumb_bounds[i] = (FgRect){x + (int)i * (tw + gap), s->lane.y, tw, th + STRIP_LABEL};
    }
    if (add) {
        s->add = wlr_scene_buffer_create(s->strip, NULL);
        s->add_bounds = (FgRect){x + (int)s->thumb_count * (tw + gap), s->lane.y, tw, th + STRIP_LABEL};
    }
    s->lane.y += th + STRIP_LABEL + gap;
    s->lane.height = MAX(1, s->lane.height - th - STRIP_LABEL - gap);
    if (s->drop) {
        wlr_scene_rect_set_size(s->drop, s->lane.width, s->lane.height);
        wlr_scene_node_set_position(&s->drop->node, s->lane.x - s->output.x, s->lane.y - s->output.y);
    }
    paint_strip(s);
}

static void reload(struct Overview *o) {
    struct Desktop *d = o->desktop;
    if (!populate(o)) {
        fg_wl_overview_end(d, NULL);
        return;
    }
    if (!d->keyboard_panel)
        wlr_seat_keyboard_notify_clear_focus(d->seat);
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        paint_strip(s);
        for (size_t i = 0; i < s->count; ++i)
            s->tiles[i].crop = (struct wlr_box){0};
    }
    refresh(o);
}

static struct Window *selected_window(struct Overview *o) {
    struct Screen *s = &o->screens[o->selected_screen];
    return o->selected < s->count ? s->tiles[o->selected].window : NULL;
}

bool fg_wl_overview_action(struct Desktop *d, int action) {
    struct Overview *o = d->overview;
    if (!o || o->closing)
        return false;
    struct Window *selected = selected_window(o);
    if (action == FG_ACT_WORKSPACE_PREV || action == FG_ACT_WORKSPACE_NEXT)
        fg_wl_switch_workspace(d, fg_workspace_step(&d->ws, d->ws.current, action == FG_ACT_WORKSPACE_NEXT ? 1 : -1));
    else if (action >= FG_ACT_WORKSPACE_1 && action < FG_ACT_MOVE_1)
        fg_wl_switch_workspace(d, (unsigned)(action - FG_ACT_WORKSPACE_1));
    else if (selected && (action == FG_ACT_MOVE_PREV || action == FG_ACT_MOVE_NEXT))
        fg_wl_move_to_workspace(selected, fg_workspace_step(&d->ws, selected->workspace, action == FG_ACT_MOVE_NEXT ? 1 : -1));
    else if (selected && action >= FG_ACT_MOVE_1 && action < FG_ACT_COUNT)
        fg_wl_move_to_workspace(selected, (unsigned)(action - FG_ACT_MOVE_1));
    else
        return false;
    if (d->overview == o)
        reload(o);
    return true;
}

/* A window left while the overview is open: drop its tile and keep browsing while any window remains. */
void fg_wl_overview_forget(struct Desktop *d, struct Window *gone) {
    struct Overview *o = d->overview;
    if (!o)
        return;
    if (o->closed == gone)
        o->closed = NULL;
    bool remaining = false;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w != gone && w->mapped && !(w->x11 && w->x11->override_redirect))
            remaining = true;
    }
    if (o->closing || o->chosen == gone || !remaining) {
        fg_wl_overview_end(d, NULL);
        return;
    }
    reload(o);
}

bool fg_wl_overview_on_output(struct Desktop *d, struct wlr_output *output) {
    struct Overview *o = d->overview;
    for (size_t i = 0; o && i < o->screen_count; ++i)
        if (o->screens[i].wlr == output)
            return true;
    return false;
}

void fg_wl_overview_end(struct Desktop *d, struct Window *chosen) {
    struct Overview *o = d->overview;
    if (!o)
        return;
    d->overview = NULL;
    if (!o->closing)
        signal_search("HideOverviewSearch", NULL);
    wl_event_source_remove(o->timer);
    if (o->wait)
        wl_event_source_remove(o->wait);
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        clear_tiles(s);
        fg_wl_snapshot_destroy(s->wallpaper);
        wlr_scene_node_destroy(&s->tree->node);
    }
    d->overview_output = NULL;
    fg_wl_restack_panels(d);
    free(o);
    if (chosen && chosen->minimized && !d->locked)
        fg_wl_minimize(chosen, false, false);
    if (chosen)
        fg_wl_focus(d, chosen);
    else
        fg_wl_refocus(d);
}

static void transition(struct Overview *o, double target) {
    int64_t now = g_get_monotonic_time();
    double velocity = 0.;
    if (o->gliding) {
        /* Carry the current speed into the new direction, so a reversal never jumps or stalls. */
        bool settled;
        double before = fg_glide_at(&o->glide, now - 4000, &settled);
        velocity = (fg_glide_at(&o->glide, now, &settled) - before) / 0.004;
    }
    o->direct = false;
    fg_glide_start(&o->glide, o->progress, velocity, target, now);
    o->gliding = true;
    fg_wl_request_frames(o->desktop);
}

bool fg_wl_overview_frame(struct Desktop *d, int64_t now) {
    struct Overview *o = d->overview;
    if (!o || !o->gliding)
        return false;
    bool done;
    o->progress = fg_glide_at(&o->glide, now, &done);
    if (done) {
        o->gliding = false;
        if (o->closing) {
            fg_wl_overview_end(d, o->chosen);
            return false;
        }
    }
    draw_tiles(o);
    return !done;
}

void fg_wl_overview_close(struct Desktop *d, struct Window *chosen) {
    struct Overview *o = d->overview;
    if (!o || o->closing)
        return;
    if (!fg_motion_enabled()) {
        fg_wl_overview_end(d, chosen);
        return;
    }
    o->chosen = chosen;
    o->closing = true;
    signal_search("HideOverviewSearch", NULL);
    transition(o, 0.);
}

/* Reads the color scheme and the GNOME high-contrast setting when the overview opens. Either schema may
 * be missing, in which case that part keeps the dark, normal-contrast look. */
static FgWlStyle overview_style(void) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    if (!schemas)
        return FG_WL_STYLE_DARK;
    bool light = false, contrast = false;
    g_autoptr(GSettingsSchema) interface =
        g_settings_schema_source_lookup(schemas, "org.gnome.desktop.interface", TRUE);
    if (interface && g_settings_schema_has_key(interface, "color-scheme")) {
        g_autoptr(GSettings) prefs = g_settings_new_full(interface, NULL, NULL);
        g_autofree char *scheme = g_settings_get_string(prefs, "color-scheme");
        light = g_str_equal(scheme, "prefer-light");
    }
    g_autoptr(GSettingsSchema) a11y =
        g_settings_schema_source_lookup(schemas, "org.gnome.desktop.a11y.interface", TRUE);
    if (a11y && g_settings_schema_has_key(a11y, "high-contrast")) {
        g_autoptr(GSettings) prefs = g_settings_new_full(a11y, NULL, NULL);
        contrast = g_settings_get_boolean(prefs, "high-contrast");
    }
    if (contrast)
        return light ? FG_WL_STYLE_CONTRAST_LIGHT : FG_WL_STYLE_CONTRAST_DARK;
    return light ? FG_WL_STYLE_LIGHT : FG_WL_STYLE_DARK;
}

/* The caption sizes chosen in Settings, read when the overview opens. */
static void caption_sizes(struct Overview *o) {
    o->title = 13;
    o->icon = 18;
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "overview-title-size") &&
        g_settings_schema_has_key(schema, "overview-icon-size")) {
        g_autoptr(GSettings) prefs = g_settings_new_full(schema, NULL, NULL);
        o->title = g_settings_get_int(prefs, "overview-title-size");
        o->icon = g_settings_get_int(prefs, "overview-icon-size");
    }
    o->caption = LABEL_GAP + fg_wl_label_height(o->title, o->icon) + LABEL_BELOW;
}

/* Lays the blurred wallpaper over the sharp copy; it fades in with the overview. */
static void soften(struct Screen *s, struct wlr_surface *bg) {
    struct wlr_client_buffer *client = bg->buffer;
    if (!client || !client->texture)
        return;
    struct Backdrop *b = backdrop_of(bg);
    if (b->surface != bg || b->seq != bg->current.seq || b->width != s->output.width ||
        b->height != s->output.height || !b->blurred) {
        if (b->blurred)
            wlr_buffer_drop(b->blurred);
        if (b->thumb)
            cairo_surface_destroy(b->thumb);
        b->thumb = NULL;
        b->blurred = fg_wl_backdrop_new(client->texture, &b->thumb);
        b->surface = bg;
        b->seq = bg->current.seq;
        b->width = s->output.width;
        b->height = s->output.height;
    }
    if (!b->blurred)
        return;
    s->blurred = wlr_scene_buffer_create(s->tree, b->blurred);
    if (!s->blurred)
        return;
    wlr_scene_buffer_set_dest_size(s->blurred, s->output.width, s->output.height);
    wlr_scene_buffer_set_filter_mode(s->blurred, WLR_SCALE_FILTER_BILINEAR);
    wlr_scene_buffer_set_opacity(s->blurred, 0.f);
}

static bool has_windows(struct Desktop *d) {
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        if (w->mapped && !(w->x11 && w->x11->override_redirect))
            return true;
    }
    return false;
}

/* Sets up one output's part of the overview: backdrop, lane and strip. The primary screen leaves room on
 * the right for the shell's search column and library. */
static bool open_screen(struct Overview *o, struct Screen *s, struct wlr_output *output, bool primary) {
    struct Desktop *d = o->desktop;
    struct wlr_box box;
    wlr_output_layout_get_box(d->layout, output, &box);
    if (wlr_box_empty(&box))
        return false;
    struct Monitor *m = output->data;
    struct wlr_box usable_box = m && m->usable.width > 0 ? m->usable : box;
    s->overview = o;
    s->wlr = output;
    s->primary = primary;
    s->scale = MAX(1.f, output->scale);
    FgRect area = {box.x, box.y, box.width, box.height};
    FgRect usable = {usable_box.x, usable_box.y, usable_box.width, usable_box.height};
    s->output = area;
    s->tree = wlr_scene_tree_create(d->overview_tree);
    if (!s->tree)
        return false;
    wlr_scene_node_set_position(&s->tree->node, area.x, area.y);
    // The bar and dock stay above the overview, so previews use the work area they leave free.
    int margin = CLAMP(MIN(usable.width, usable.height) / 20, 12, 46);
    int library = primary ? CLAMP(area.width * 42 / 100, 220, 540) + 32 : 0;
    int right = MIN(usable.x + usable.width, area.x + area.width - library) - margin;
    s->lane = (FgRect){usable.x + margin, usable.y + margin, MAX(1, right - usable.x - margin),
                       MAX(1, usable.height - 2 * margin)};
    /* A dock that hides reserves no space, but over the overview nothing covers it, so it shows (or comes up
     * under the pointer). Keep the previews and their captions off its whole surface, magnified icons included. */
    struct wlr_box dock;
    uint32_t anchor = 0;
    if (m && fg_wl_dock_box(m, &dock, &anchor)) {
        enum { CLEAR = 8 };
        bool left = (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) && !(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        bool side = left || ((anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) && !(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT));
        int x2 = s->lane.x + s->lane.width, y2 = s->lane.y + s->lane.height;
        if (left)
            s->lane.x = MAX(s->lane.x, dock.x + dock.width + CLEAR);
        else if (side)
            x2 = MIN(x2, dock.x - CLEAR);
        else
            y2 = MIN(y2, dock.y - CLEAR);
        s->lane.width = MAX(1, x2 - s->lane.x);
        s->lane.height = MAX(1, y2 - s->lane.y);
    }
    s->base_lane = s->lane;
    // A fresh copy of this output's wallpaper lies beneath its previews.
    struct Panel *panel;
    wl_list_for_each(panel, &d->panels, link) {
        if (!panel->mapped || panel->surface->current.layer != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND)
            continue;
        int x, y;
        if (!wlr_scene_node_coords(&panel->scene->tree->node, &x, &y))
            continue;
        struct wlr_surface *bg = panel->surface->surface;
        if (!bg->buffer || x != area.x || y != area.y || bg->current.width != area.width ||
            bg->current.height != area.height)
            continue;
        s->wallpaper = fg_wl_snapshot_new(s->tree);
        if (s->wallpaper) {
            fg_wl_snapshot_update(s->wallpaper, bg, (struct wlr_box){0, 0, area.width, area.height}, false);
            fg_wl_snapshot_place(s->wallpaper, (FgRect){0, 0, area.width, area.height}, 1.f);
        }
        if (o->blur)
            soften(s, bg);
        break;
    }
    s->shade = wlr_scene_rect_create(s->tree, area.width, area.height, s->wallpaper ? o->veil : o->fallback);
    s->cards = wlr_scene_tree_create(s->tree);
    if (!s->cards)
        return false;
    static const float tint[4] = {0.04f * .16f, 0.52f * .16f, 1.f * .16f, .16f}; /* premultiplied accent */
    s->drop = wlr_scene_rect_create(s->tree, s->lane.width, s->lane.height, tint);
    if (s->drop) {
        wlr_scene_node_place_below(&s->drop->node, &s->cards->node);
        wlr_scene_node_set_enabled(&s->drop->node, false);
    }
    build_strip(s);
    return true;
}

static void show_search(struct Overview *o) {
    FgRect a = o->screens[o->primary].output;
    signal_search("ShowOverviewSearch", g_variant_new("(ii)", a.x + a.width / 2, a.y + a.height / 2));
}

void fg_wl_overview_toggle(struct Desktop *d) {
    if (d->overview) {
        if (!d->overview->closing)
            fg_wl_overview_close(d, NULL);
        else {
            struct Overview *o = d->overview;
            o->closing = false;
            o->chosen = NULL;
            transition(o, 1.);
            show_search(o);
        }
        return;
    }
    fg_wl_gestures_cancel(d);
    fg_wl_motion_cancel_all(d);
    fg_wl_aside_return_all(d);
    fg_wl_sync_workspace_count(d);
    /* With no windows on any workspace the shell shows its library instead. */
    if (!has_windows(d)) {
        fg_toggle_overview();
        return;
    }
    struct Overview *o = calloc(1, sizeof(*o));
    if (!o)
        return;
    o->timer = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), refresh, o);
    if (!o->timer) {
        free(o);
        return;
    }
    d->overview = o;
    o->desktop = d;
    o->style = overview_style();
    caption_sizes(o);
    fg_wl_style_backdrop(o->style, o->veil, o->fallback, &o->blur);
    o->progress = fg_motion_enabled() ? 0. : 1.;
    struct wlr_output *pressed = wlr_output_layout_output_at(d->layout, d->cursor->x, d->cursor->y);
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        if (o->screen_count == SCREENS_MAX || !lo->output->enabled)
            continue;
        bool primary = lo->output == pressed || (!pressed && o->screen_count == 0);
        if (!open_screen(o, &o->screens[o->screen_count], lo->output, primary)) {
            if (o->screens[o->screen_count].tree)
                wlr_scene_node_destroy(&o->screens[o->screen_count].tree->node);
            o->screens[o->screen_count] = (struct Screen){0};
            continue;
        }
        if (primary)
            o->primary = o->screen_count;
        ++o->screen_count;
    }
    if (!o->screen_count) {
        fg_wl_overview_end(d, NULL);
        return;
    }
    d->overview_output = o->screens[o->primary].wlr;
    fg_wl_restack_panels(d);
    if (!populate(o)) {
        fg_wl_overview_end(d, NULL);
        return;
    }
    wlr_seat_keyboard_notify_clear_focus(d->seat);
    wlr_seat_pointer_notify_clear_focus(d->seat);
    wlr_cursor_set_xcursor(d->cursor, d->xcursors, "left_ptr");
    refresh(o);
    if (following) {
        o->direct = true;
        o->progress = 0.;
        draw_tiles(o);
        return;
    }
    if (o->progress < 1.)
        transition(o, 1.);
    else
        draw_tiles(o);
    show_search(o);
}

/* ---- A trackpad swipe drives the overview: the cards follow the fingers, then glide on. ---- */

double fg_wl_overview_follow_begin(struct Desktop *d) {
    if (d->locked)
        return -1.;
    if (!d->overview) {
        if (!has_windows(d))
            return -1.;
        following = true;
        fg_wl_overview_toggle(d);
        following = false;
        return d->overview ? 0. : -1.;
    }
    struct Overview *o = d->overview;
    o->direct = true;
    o->gliding = false;
    return o->closing ? o->progress : MAX(o->progress, 0.);
}

bool fg_wl_overview_shown(struct Desktop *d) {
    return d->overview && !d->overview->closing;
}

void fg_wl_overview_follow(struct Desktop *d, double progress) {
    struct Overview *o = d->overview;
    if (!o || !o->direct)
        return;
    o->progress = CLAMP(progress, 0., 1.);
    draw_tiles(o);
}

void fg_wl_overview_follow_end(struct Desktop *d, bool open, double velocity) {
    struct Overview *o = d->overview;
    if (!o || !o->direct)
        return;
    bool was_closing = o->closing;
    o->closing = !open;
    if (open) {
        o->chosen = NULL;
        show_search(o);
    } else if (!was_closing) {
        o->chosen = NULL;
        signal_search("HideOverviewSearch", NULL);
    }
    if (!fg_motion_enabled()) {
        o->progress = open;
        if (!open) {
            fg_wl_overview_end(d, o->chosen);
            return;
        }
        draw_tiles(o);
        return;
    }
    fg_glide_start(&o->glide, o->progress, velocity, open ? 1. : 0., g_get_monotonic_time());
    o->gliding = true;
    fg_wl_request_frames(d);
}

bool fg_wl_overview_queue_text(struct Desktop *d, struct wlr_keyboard *kb, uint32_t sym, uint32_t code,
                               uint32_t time) {
    struct Overview *o = d->overview;
    if (!o || o->has_search || (xkb_keysym_to_utf32(sym) < 32 && sym != XKB_KEY_BackSpace))
        return false;
    if (o->pending_count < G_N_ELEMENTS(o->pending))
        o->pending[o->pending_count++] = (struct PendingKey){kb->modifiers, code, time};
    return true;
}

void fg_wl_overview_search_ready(struct Desktop *d) {
    struct Overview *o = d->overview;
    if (!o)
        return;
    o->has_search = true;
    for (size_t i = 0; i < o->pending_count; ++i) {
        struct PendingKey *p = &o->pending[i];
        wlr_seat_keyboard_notify_modifiers(d->seat, &p->modifiers);
        wlr_seat_keyboard_notify_key(d->seat, p->time, p->code, WL_KEYBOARD_KEY_STATE_PRESSED);
        wlr_seat_keyboard_notify_key(d->seat, p->time, p->code, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    o->pending_count = 0;
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(d->seat);
    if (kb)
        wlr_seat_keyboard_notify_modifiers(d->seat, &kb->modifiers);
}

void fg_wl_overview_key(struct Desktop *d, uint32_t sym, bool shift) {
    struct Overview *o = d->overview;
    if (sym == XKB_KEY_Escape) {
        fg_wl_overview_close(d, NULL);
        return;
    }
    struct Screen *s = &o->screens[o->selected_screen];
    if (!s->count) {
        /* Start on the first screen that has windows, beginning with the primary one. */
        for (size_t k = 0; k < o->screen_count && !s->count; ++k)
            s = &o->screens[(o->primary + k) % o->screen_count];
        if (!s->count)
            return;
        o->selected_screen = (size_t)(s - o->screens);
        o->selected = 0;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        fg_wl_overview_close(d, selected_window(o));
        return;
    }
    int offset;
    if (sym == XKB_KEY_Left || sym == XKB_KEY_ISO_Left_Tab || (sym == XKB_KEY_Tab && shift))
        offset = -1;
    else if (sym == XKB_KEY_Right || sym == XKB_KEY_Tab)
        offset = 1;
    else if (sym == XKB_KEY_Up)
        offset = -(int)s->columns;
    else if (sym == XKB_KEY_Down)
        offset = (int)s->columns;
    else
        return;
    int next = (int)o->selected + offset;
    if ((sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) && (next < 0 || next >= (int)s->count) &&
        o->screen_count > 1) {
        /* Tab runs on to the next screen that has windows. */
        size_t k = o->selected_screen;
        do
            k = (k + o->screen_count + (offset > 0 ? 1 : -1)) % o->screen_count;
        while (!o->screens[k].count);
        o->selected_screen = k;
        o->selected = offset > 0 ? 0 : o->screens[k].count - 1;
    } else {
        o->selected = (size_t)((next % (int)s->count + (int)s->count) % (int)s->count);
    }
    o->marked = true;
    o->marked_by_pointer = false;
    o->close_lit = false;
    draw_tiles(o);
}

/* The preview (or its caption) under a layout point, or -1; *screen receives its screen. */
static ssize_t tile_at(struct Overview *o, double x, double y, size_t *screen) {
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        for (size_t i = 0; i < s->count; ++i) {
            struct Tile *t = &s->tiles[i];
            FgRect b = t->shown;
            int below = t->label_height ? LABEL_GAP + t->label_height : 0;
            if (x >= b.x && y >= b.y && x < b.x + b.width && y < b.y + b.height + below) {
                *screen = k;
                return (ssize_t)i;
            }
        }
    }
    return -1;
}

static bool within(FgRect b, double x, double y) {
    return x >= b.x && y >= b.y && x < b.x + b.width && y < b.y + b.height;
}

/* A dragged preview follows the pointer from where it was taken; over the strip it shrinks to about a
 * desktop thumbnail, so the thumbnail under it stays visible. */
static FgRect dragged_box(struct Overview *o, struct Tile *tile) {
    struct Desktop *d = o->desktop;
    double w = tile->bounds.width, h = tile->bounds.height;
    if (o->drag.kind == DROP_WORKSPACE || o->drag.kind == DROP_ADD) {
        struct Screen *t = &o->screens[o->drag.target_screen];
        FgRect b = o->drag.kind == DROP_ADD ? t->add_bounds : t->thumb_bounds[o->drag.target_workspace];
        double k = MIN(1., .7 * b.width / MAX(1., w));
        w *= k;
        h *= k;
    }
    return (FgRect){(int)(d->cursor->x - o->drag.fx * w), (int)(d->cursor->y - o->drag.fy * h), (int)w, (int)h};
}

static bool add_workspace(struct Overview *o) {
    struct Desktop *d = o->desktop;
    unsigned count = d->ws.count;
    if (count >= FG_WORKSPACES_MAX || !fg_workspace_count_store(count + 1))
        return false;
    fg_wl_sync_workspace_count(d);
    return d->ws.count > count;
}

/* The strips change shape when a desktop is added; the previews make room again. */
static void rebuild_strips(struct Overview *o) {
    for (size_t k = 0; k < o->screen_count; ++k)
        build_strip(&o->screens[k]);
    reload(o);
}

/* The marked preview's close button under a layout point. */
static struct Tile *close_at(struct Overview *o, double x, double y) {
    if (!o->marked || o->closing || o->drag.moving)
        return NULL;
    struct Screen *s = &o->screens[o->selected_screen];
    if (o->selected >= s->count)
        return NULL;
    struct Tile *t = &s->tiles[o->selected];
    double cx = t->shown.x + CLOSE_INSET, cy = t->shown.y + CLOSE_INSET;
    return hypot(x - cx, y - cy) <= CLOSE_HIT ? t : NULL;
}

/* A window asked to close may ask back first (unsaved changes): if it is still there after a moment, the
 * overview steps aside and shows it. */
static int closed_check(void *data) {
    struct Overview *o = data;
    wl_event_source_remove(o->wait);
    o->wait = NULL;
    struct Window *w = o->closed;
    o->closed = NULL;
    if (w && w->mapped && o->desktop->overview == o && !o->closing)
        fg_wl_overview_close(o->desktop, w);
    return 0;
}

static void close_window(struct Overview *o, struct Window *w) {
    if (w->xdg)
        wlr_xdg_toplevel_send_close(w->xdg);
    else
        wlr_xwayland_surface_close(w->x11);
    o->closed = w;
    o->close_lit = false;
    if (!o->wait)
        o->wait = wl_event_loop_add_timer(wl_display_get_event_loop(o->desktop->display), closed_check, o);
    if (o->wait)
        wl_event_source_timer_update(o->wait, 700);
}

void fg_wl_overview_click(struct Desktop *d) {
    struct Overview *o = d->overview;
    double x = d->cursor->x, y = d->cursor->y;
    struct Tile *closing = close_at(o, x, y);
    if (closing) {
        close_window(o, closing->window);
        return;
    }
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        for (unsigned i = 0; i < s->thumb_count; ++i) {
            if (within(s->thumb_bounds[i], x, y)) {
                fg_wl_switch_workspace(d, i);
                reload(o);
                return;
            }
        }
        if (s->add && within(s->add_bounds, x, y)) {
            if (add_workspace(o))
                rebuild_strips(o);
            return;
        }
    }
    size_t screen = 0;
    ssize_t hit = tile_at(o, x, y, &screen);
    if (hit < 0) {
        fg_wl_overview_close(d, NULL);
        return;
    }
    /* The preview is held: a release without moving picks the window, moving drags it. */
    struct Tile *t = &o->screens[screen].tiles[hit];
    o->drag = (struct Drag){.held = true, .screen = screen, .index = (size_t)hit, .window = t->window, .x = x, .y = y,
                            .fx = CLAMP((x - t->shown.x) / MAX(1, t->shown.width), 0., 1.),
                            .fy = CLAMP((y - t->shown.y) / MAX(1, t->shown.height), 0., 1.)};
}

static void find_target(struct Overview *o, double x, double y) {
    o->drag.kind = DROP_NONE;
    for (size_t k = 0; k < o->screen_count; ++k) {
        struct Screen *s = &o->screens[k];
        for (unsigned i = 0; i < s->thumb_count; ++i) {
            if (within(s->thumb_bounds[i], x, y)) {
                o->drag.kind = DROP_WORKSPACE;
                o->drag.target_screen = k;
                o->drag.target_workspace = i;
                return;
            }
        }
        if (s->add && within(s->add_bounds, x, y)) {
            o->drag.kind = DROP_ADD;
            o->drag.target_screen = k;
            return;
        }
        if (k != o->drag.screen && within(s->output, x, y)) {
            o->drag.kind = DROP_SCREEN;
            o->drag.target_screen = k;
            return;
        }
    }
}

static void follow_drag(struct Overview *o) {
    struct Desktop *d = o->desktop;
    struct Drag *g = &o->drag;
    double x = d->cursor->x, y = d->cursor->y;
    if (!g->moving) {
        if (hypot(x - g->x, y - g->y) < 6)
            return;
        g->moving = true;
        /* Lift the preview above everything, other screens included. */
        struct Screen *s = &o->screens[g->screen];
        wlr_scene_node_raise_to_top(&s->tree->node);
        wlr_scene_node_raise_to_top(&s->tiles[g->index].tree->node);
    }
    enum DropKind kind = g->kind;
    size_t screen = g->target_screen;
    unsigned workspace = g->target_workspace;
    find_target(o, x, y);
    if (kind != g->kind || screen != g->target_screen || workspace != g->target_workspace)
        for (size_t k = 0; k < o->screen_count; ++k)
            paint_strip(&o->screens[k]);
    draw_tiles(o);
}

void fg_wl_overview_release(struct Desktop *d) {
    struct Overview *o = d->overview;
    if (!o || !o->drag.held || o->closing)
        return;
    struct Drag g = o->drag;
    o->drag = (struct Drag){0};
    if (!g.moving) {
        fg_wl_overview_close(d, g.window);
        return;
    }
    struct Window *w = g.window;
    struct wlr_output *there = g.target_screen != g.screen ? o->screens[g.target_screen].wlr : NULL;
    switch (g.kind) {
    case DROP_WORKSPACE:
        if (there)
            fg_wl_move_to_output(w, there);
        fg_wl_move_to_workspace(w, g.target_workspace);
        break;
    case DROP_ADD:
        if (!add_workspace(o))
            break;
        if (there)
            fg_wl_move_to_output(w, there);
        fg_wl_move_to_workspace(w, d->ws.count - 1);
        rebuild_strips(o);
        return;
    case DROP_SCREEN:
        fg_wl_move_to_output(w, there);
        break;
    case DROP_NONE:
        break;
    }
    reload(o);
}

/* The pointer marks the preview it rests on, as the arrow keys do. */
void fg_wl_overview_hover(struct Desktop *d) {
    struct Overview *o = d->overview;
    if (!o || o->closing)
        return;
    if (o->drag.held) {
        follow_drag(o);
        return;
    }
    bool lit = close_at(o, d->cursor->x, d->cursor->y) != NULL;
    if (lit != o->close_lit) {
        o->close_lit = lit;
        draw_tiles(o);
    }
    if (lit)
        return; /* the button pokes out of its preview: keep that preview marked */
    size_t screen = 0;
    ssize_t hit = tile_at(o, d->cursor->x, d->cursor->y, &screen);
    if (hit >= 0 && (!o->marked || o->selected_screen != screen || o->selected != (size_t)hit)) {
        o->selected_screen = screen;
        o->selected = (size_t)hit;
        o->marked = o->marked_by_pointer = true;
        draw_tiles(o);
    } else if (hit < 0 && o->marked && o->marked_by_pointer) {
        o->marked = false;
        draw_tiles(o);
    }
}
