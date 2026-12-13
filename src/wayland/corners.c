/* Rounded corners for windows that do not draw their own (Xwayland, Qt, most non-GTK apps).
 *
 * The wlroots scene graph (still in 0.20) cannot mask a buffer, so the window's main surface is drawn as
 * horizontal strips of the same buffer: the scene surface's own node keeps the middle part and one
 * extra node per pixel row covers the top and bottom bands, each inset to follow a 10px arc.
 * The strips share the client buffer's texture. Snapped, maximized and fullscreen windows, and
 * windows whose frame has shadows (GTK client-side decorations round themselves), stay square. */
#include "internal.h"
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_shell.h>

enum { RADIUS = 10, ROWS = 2 * RADIUS };

struct Corners {
    struct Window *window;
    struct wlr_surface *surface;
    struct wlr_scene_buffer *rows[ROWS];
    int insets[RADIUS];
    bool rounded;
    struct wl_listener commit;
    struct wl_list link;
};

static struct wl_list all = {&all, &all};
static const char tag[] = "stillo-corner"; /* node->data marker for the strips */

static struct Corners *find(struct Window *w) {
    struct Corners *c;
    wl_list_for_each(c, &all, link) if (c->window == w) return c;
    return NULL;
}

static struct wlr_scene_buffer *main_buffer(struct Window *w, struct wlr_surface *surface) {
    struct wlr_scene_buffer *found = NULL;
    struct wl_list *children = &w->tree->children;
    /* Breadth-first is unnecessary: the main surface's buffer is the first buffer whose scene surface is ours. */
    struct wlr_scene_node *stack[64];
    int depth = 0;
    struct wlr_scene_node *node;
    wl_list_for_each(node, children, link) if (depth < 64) stack[depth++] = node;
    while (depth && !found) {
        node = stack[--depth];
        if (node->type == WLR_SCENE_NODE_BUFFER) {
            struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(node);
            struct wlr_scene_surface *s = wlr_scene_surface_try_from_buffer(b);
            if (s && s->surface == surface) found = b;
        } else if (node->type == WLR_SCENE_NODE_TREE) {
            struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
            struct wlr_scene_node *child;
            wl_list_for_each(child, &tree->children, link) if (depth < 64) stack[depth++] = child;
        }
    }
    return found;
}

static bool floating(struct Window *w) {
    if (w->zone != FG_ZONE_NONE) return false;
    if (w->xdg) return !w->xdg->current.maximized && !w->xdg->current.fullscreen;
    if (w->x11) return !w->x11->override_redirect && !w->x11->fullscreen &&
                       !(w->x11->maximized_horz && w->x11->maximized_vert);
    return false;
}

/* GTK and other client-side frames with shadows set a window geometry inside the surface. */
static bool frameless(struct Window *w, struct wlr_surface *s) {
    if (!w->xdg) return true;
    struct wlr_box g = w->xdg->base->current.geometry;
    return wlr_box_empty(&g) || (g.x <= 0 && g.y <= 0 && g.width >= s->current.width &&
                                 g.height >= s->current.height);
}

static void drop_rows(struct Corners *c) {
    for (int i = 0; i < ROWS; ++i) {
        if (c->rows[i]) wlr_scene_node_destroy(&c->rows[i]->node);
        c->rows[i] = NULL;
    }
}

static void square(struct Corners *c, struct wlr_scene_buffer *main) {
    drop_rows(c);
    if (c->rounded && main) {
        /* The scene surface resets source box and size on its next commit; restore them now. */
        wlr_scene_node_set_position(&main->node, 0, 0);
        wlr_scene_buffer_set_source_box(main, NULL);
        wlr_scene_buffer_set_dest_size(main, c->surface->current.width, c->surface->current.height);
        wlr_scene_buffer_set_opaque_region(main, &c->surface->opaque_region);
    }
    c->rounded = false;
}

static void shape(struct Corners *c) {
    struct Window *w = c->window;
    struct wlr_surface *s = c->surface;
    struct wlr_scene_buffer *main = main_buffer(w, s);
    int width = s->current.width, height = s->current.height;
    if (!main || !s->buffer || !w->mapped || !floating(w) || !frameless(w, s) ||
        s->current.transform != WL_OUTPUT_TRANSFORM_NORMAL || width <= 4 * RADIUS || height <= 4 * RADIUS) {
        square(c, main);
        return;
    }
    struct wlr_fbox src;
    wlr_surface_get_buffer_source_box(s, &src);
    double kx = src.width / width, ky = src.height / height;
    /* Middle band: the scene surface's own node, so frame callbacks and output tracking stay intact. */
    struct wlr_fbox middle = {src.x, src.y + RADIUS * ky, src.width, (height - 2 * RADIUS) * ky};
    wlr_scene_buffer_set_source_box(main, &middle);
    wlr_scene_buffer_set_dest_size(main, width, height - 2 * RADIUS);
    wlr_scene_node_set_position(&main->node, 0, RADIUS);
    pixman_region32_t none;
    pixman_region32_init(&none);
    wlr_scene_buffer_set_opaque_region(main, &none);
    pixman_region32_fini(&none);
    for (int i = 0; i < ROWS; ++i) {
        int y = i < RADIUS ? i : height - 1 - (i - RADIUS);
        /* Under our title bar the top corners belong to the bar, which rounds them itself. */
        int inset = i < RADIUS && w->bar ? 0 : c->insets[i < RADIUS ? i : i - RADIUS];
        /* The strips wait for the client's GPU work like the surface's own node (explicit sync). */
        if (!c->rows[i]) {
            c->rows[i] = fg_wl_surface_buffer_node(main->node.parent, s);
            if (!c->rows[i]) continue;
            c->rows[i]->node.data = (void *)tag;
        } else {
            fg_wl_show_surface_buffer(c->rows[i], s, &s->buffer_damage);
        }
        struct wlr_fbox row = {src.x + inset * kx, src.y + y * ky, (width - 2 * inset) * kx, ky};
        wlr_scene_buffer_set_source_box(c->rows[i], &row);
        wlr_scene_buffer_set_dest_size(c->rows[i], width - 2 * inset, 1);
        wlr_scene_node_set_position(&c->rows[i]->node, main->node.x + inset, main->node.y - RADIUS + y);
        wlr_scene_node_place_above(&c->rows[i]->node, &main->node);
    }
    c->rounded = true;
}

static void committed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Corners *c = wl_container_of(listener, c, commit);
    shape(c);
}

void fg_wl_corners_attach(struct Window *w) {
    struct wlr_surface *s = fg_wl_surface(w);
    if (!s || find(w) || (w->x11 && w->x11->override_redirect)) return;
    struct Corners *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->window = w;
    c->surface = s;
    for (int y = 0; y < RADIUS; ++y) {
        int inset = 0; /* first pixel whose centre lies inside the arc */
        while (inset < RADIUS && (2 * RADIUS - 2 * inset - 1) * (2 * RADIUS - 2 * inset - 1) +
                                 (2 * RADIUS - 2 * y - 1) * (2 * RADIUS - 2 * y - 1) > 4 * RADIUS * RADIUS)
            ++inset;
        c->insets[y] = inset;
    }
    /* Added after the scene surface's own commit listener, so this runs once it has updated the node. */
    watch(&s->events.commit, &c->commit, committed);
    wl_list_insert(&all, &c->link);
    shape(c);
}

void fg_wl_corners_detach(struct Window *w) {
    struct Corners *c = find(w);
    if (!c) return;
    square(c, main_buffer(w, c->surface));
    wl_list_remove(&c->commit.link);
    wl_list_remove(&c->link);
    free(c);
}

/* Placement changes without a new buffer (snapping back to floating keeps the size, for example). */
void fg_wl_corners_refresh(struct Window *w) {
    struct Corners *c = find(w);
    if (c) shape(c);
}

/* Input over a strip goes to the window's surface, in surface coordinates. */
struct wlr_surface *fg_wl_corner_surface(struct wlr_scene_buffer *buffer, double *sx, double *sy) {
    if (!buffer || buffer->node.data != tag) return NULL;
    struct Corners *c;
    wl_list_for_each(c, &all, link) {
        for (int i = 0; i < ROWS; ++i) {
            if (c->rows[i] != buffer) continue;
            int inset = i < RADIUS && c->window->bar ? 0 : c->insets[i < RADIUS ? i : i - RADIUS];
            int y = i < RADIUS ? i : c->surface->current.height - 1 - (i - RADIUS);
            *sx += inset;
            *sy += y;
            return c->surface;
        }
    }
    return NULL;
}
