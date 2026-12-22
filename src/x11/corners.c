/* Hot corners on Xorg: each corner that has an action gets a tiny window that only takes input, so nothing runs
 * until the pointer reaches it. It is taken away as soon as it has acted, so a click in the very corner still
 * reaches what is there, and put back once the pointer has left. While an app holds the pointer (a drag, a game,
 * an open menu) the server sends no enter event, so the corner does nothing. */
#include "corners.h"
#include "../core/hot-corners.h"

#include <glib.h>
#include <stdlib.h>

enum { SPOTS_MAX = 64, LEFT_CHECK_MS = 200 };

typedef struct {
    xcb_window_t window;
    FgCorner corner;
    FgRect display;
} Spot;

struct FgX11Corners {
    xcb_connection_t *c;
    xcb_window_t root;
    void (*run)(void *data, int action, FgRect display);
    void *data;
    Spot spots[SPOTS_MAX];
    int count, at; /* at: the spot the pointer is in, or -1 */
    guint wait, leave;
};

FgX11Corners *fg_x11_corners_new(xcb_connection_t *c, xcb_window_t root,
                                 void (*run)(void *data, int action, FgRect display), void *data) {
    FgX11Corners *k = calloc(1, sizeof(*k));
    if (!k) return NULL;
    k->c = c;
    k->root = root;
    k->run = run;
    k->data = data;
    k->at = -1;
    return k;
}

static void clear(FgX11Corners *k) {
    if (k->wait) g_source_remove(k->wait);
    if (k->leave) g_source_remove(k->leave);
    k->wait = k->leave = 0;
    k->at = -1;
    for (int i = 0; i < k->count; ++i) xcb_destroy_window(k->c, k->spots[i].window);
    k->count = 0;
}

void fg_x11_corners_arrange(FgX11Corners *k, const FgRect *displays, int count) {
    if (!k) return;
    clear(k);
    for (int corner = 0; corner < FG_CORNER_COUNT; ++corner) {
        if (fg_corner_action(corner) < 0) continue;
        for (int i = 0; i < count && k->count < SPOTS_MAX; ++i) {
            FgRect o = displays[i];
            if (!fg_corner_active(o, corner, displays, count)) continue;
            bool right = corner == FG_CORNER_TOP_RIGHT || corner == FG_CORNER_BOTTOM_RIGHT;
            bool bottom = corner == FG_CORNER_BOTTOM_LEFT || corner == FG_CORNER_BOTTOM_RIGHT;
            Spot *s = &k->spots[k->count++];
            *s = (Spot){xcb_generate_id(k->c), corner, o};
            uint32_t values[] = {1, XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW};
            xcb_create_window(k->c, 0, s->window, k->root,
                              (int16_t)(right ? o.x + o.width - FG_CORNER_REACH : o.x),
                              (int16_t)(bottom ? o.y + o.height - FG_CORNER_REACH : o.y), FG_CORNER_REACH,
                              FG_CORNER_REACH, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                              XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
            xcb_map_window(k->c, s->window);
        }
    }
    xcb_flush(k->c);
}

int fg_x11_corners_count(const FgX11Corners *k) {
    return k ? k->count : 0;
}

void fg_x11_corners_stack(FgX11Corners *k, xcb_window_t above) {
    if (!k || !above) return;
    uint32_t values[] = {above, XCB_STACK_MODE_ABOVE};
    for (int i = 0; i < k->count; ++i)
        xcb_configure_window(k->c, k->spots[i].window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values);
}

/* The corner works again. */
static void put_back(FgX11Corners *k) {
    Spot *s = &k->spots[k->at];
    if (k->leave) g_source_remove(k->leave);
    k->leave = 0;
    k->at = -1;
    xcb_map_window(k->c, s->window);
    xcb_flush(k->c);
}

static gboolean check_left(gpointer data) {
    FgX11Corners *k = data;
    Spot *s = &k->spots[k->at];
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(k->c, xcb_query_pointer(k->c, k->root), NULL);
    bool left = !p || !p->same_screen || fg_corner_left(s->display, s->corner, p->root_x, p->root_y);
    free(p);
    if (!left) return G_SOURCE_CONTINUE;
    k->leave = 0;
    put_back(k);
    return G_SOURCE_REMOVE;
}

/* This visit is used up: the corner is out of the way until the pointer has left. */
static void spend(FgX11Corners *k) {
    xcb_unmap_window(k->c, k->spots[k->at].window);
    if (!k->leave) k->leave = g_timeout_add(LEFT_CHECK_MS, check_left, k);
    xcb_flush(k->c);
}

static gboolean rested(gpointer data) {
    FgX11Corners *k = data;
    k->wait = 0;
    Spot s = k->spots[k->at];
    spend(k);
    int action = fg_corner_action(s.corner);
    if (action >= 0) k->run(k->data, action, s.display);
    xcb_flush(k->c);
    return G_SOURCE_REMOVE;
}

bool fg_x11_corners_event(FgX11Corners *k, xcb_generic_event_t *event) {
    unsigned type = event->response_type & 0x7f;
    if (!k || (type != XCB_ENTER_NOTIFY && type != XCB_LEAVE_NOTIFY)) return false;
    xcb_enter_notify_event_t *e = (void *)event; /* a leave event has the same layout */
    int at = -1;
    for (int i = 0; i < k->count; ++i)
        if (k->spots[i].window == e->event) at = i;
    if (at < 0) return false;
    if (type == XCB_LEAVE_NOTIFY) {
        if (k->at == at && k->wait) {
            g_source_remove(k->wait);
            k->wait = 0;
            k->at = -1;
        }
        return true;
    }
    if (k->at >= 0) {
        if (k->at == at) return true;
        if (k->leave) put_back(k); /* straight from one corner to another */
        if (k->wait) g_source_remove(k->wait);
        k->wait = 0;
    }
    k->at = at;
    /* A drag or an open menu that ends in the corner only now says that the pointer is here. */
    if (e->mode == XCB_NOTIFY_MODE_UNGRAB ||
        (e->state & (XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3))) {
        spend(k);
        return true;
    }
    int delay = fg_corner_delay();
    if (delay > 0) k->wait = g_timeout_add((guint)delay, rested, k);
    else rested(k);
    return true;
}

void fg_x11_corners_free(FgX11Corners *k) {
    if (!k) return;
    clear(k);
    free(k);
}
