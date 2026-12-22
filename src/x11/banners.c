/* Notification banners the pointer rests on, on Xorg. dunst's banners are an override-redirect window of
 * class "Dunst", so the window manager never manages it: it is found when it maps (the root's
 * SubstructureNotify), and its enter, leave and button-release events are selected (button presses belong
 * to dunst alone). With notification-hover "dismiss", the banner under a pointer that stayed for
 * FG_BANNER_DWELL_MS gets a right click, which dunst answers by closing it (mouse_right_click =
 * close_current). A click of the person's own stops that until the pointer leaves. */
#include "banners.h"
#include "../core/banner-hover.h"

#include <glib.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb_icccm.h>

struct FgX11Banners {
    xcb_connection_t *c;
    xcb_window_t root, banner;
    bool over, touched;
    guint wait;
};

FgX11Banners *fg_x11_banners_new(xcb_connection_t *c, xcb_window_t root) {
    FgX11Banners *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->c = c;
    b->root = root;
    return b;
}

static bool is_dunst(FgX11Banners *b, xcb_window_t window) {
    xcb_icccm_get_wm_class_reply_t names;
    if (!xcb_icccm_get_wm_class_reply(b->c, xcb_icccm_get_wm_class(b->c, window), &names, NULL)) return false;
    bool dunst = (names.class_name && strcmp(names.class_name, "Dunst") == 0) ||
                 (names.instance_name && strcmp(names.instance_name, "dunst") == 0);
    xcb_icccm_get_wm_class_reply_wipe(&names);
    return dunst;
}

static gboolean dwell(gpointer data);

static void wait_again(FgX11Banners *b, bool on) {
    if (b->wait) g_source_remove(b->wait);
    b->wait = on ? g_timeout_add(FG_BANNER_DWELL_MS, dwell, b) : 0;
}

static void click(FgX11Banners *b, uint8_t type, int16_t x, int16_t y, int16_t root_x, int16_t root_y) {
    xcb_button_press_event_t e;
    memset(&e, 0, sizeof(e));
    e.response_type = type;
    e.detail = 3;
    e.time = XCB_CURRENT_TIME;
    e.root = b->root;
    e.event = b->banner;
    e.child = XCB_NONE;
    e.event_x = x;
    e.event_y = y;
    e.root_x = root_x;
    e.root_y = root_y;
    e.same_screen = 1;
    if (type == XCB_BUTTON_RELEASE) e.state = XCB_BUTTON_MASK_3;
    xcb_send_event(b->c, 0, b->banner, type == XCB_BUTTON_PRESS ? XCB_EVENT_MASK_BUTTON_PRESS
                                                               : XCB_EVENT_MASK_BUTTON_RELEASE, (const char *)&e);
}

static gboolean dwell(gpointer data) {
    FgX11Banners *b = data;
    b->wait = 0;
    if (!b->banner || !b->over || b->touched || !fg_banner_hover_dismisses()) return G_SOURCE_REMOVE;
    xcb_query_pointer_reply_t *at = xcb_query_pointer_reply(b->c, xcb_query_pointer(b->c, b->banner), NULL);
    if (!at) return G_SOURCE_REMOVE;
    bool inside = at->same_screen && at->win_x >= 0 && at->win_y >= 0;
    xcb_get_geometry_reply_t *size = inside ? xcb_get_geometry_reply(b->c, xcb_get_geometry(b->c, b->banner), NULL) : NULL;
    inside = size && at->win_x < size->width && at->win_y < size->height;
    bool held = at->mask & (XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3);
    if (inside && !held) {
        click(b, XCB_BUTTON_PRESS, at->win_x, at->win_y, at->root_x, at->root_y);
        click(b, XCB_BUTTON_RELEASE, at->win_x, at->win_y, at->root_x, at->root_y);
        xcb_flush(b->c);
        wait_again(b, true); /* the banner that slides up under the pointer gets a wait of its own */
    }
    free(size);
    free(at);
    return G_SOURCE_REMOVE;
}

bool fg_x11_banners_event(FgX11Banners *b, xcb_generic_event_t *event) {
    if (!b) return false;
    switch (event->response_type & 0x7f) {
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *e = (void *)event;
        if (e->event != b->root || !e->override_redirect || e->window == b->banner || !is_dunst(b, e->window))
            return false;
        b->banner = e->window;
        b->over = b->touched = false;
        uint32_t mask = XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_BUTTON_RELEASE;
        xcb_change_window_attributes(b->c, b->banner, XCB_CW_EVENT_MASK, &mask);
        xcb_flush(b->c);
        return false;
    }
    case XCB_DESTROY_NOTIFY:
        if (((xcb_destroy_notify_event_t *)event)->window == b->banner) {
            b->banner = XCB_NONE;
            wait_again(b, false);
        }
        return false;
    case XCB_ENTER_NOTIFY:
        if (((xcb_enter_notify_event_t *)event)->event != b->banner) return false;
        if (!b->over) {
            b->over = true;
            b->touched = false;
            wait_again(b, fg_banner_hover_dismisses());
        }
        return true;
    case XCB_LEAVE_NOTIFY: {
        xcb_leave_notify_event_t *e = (void *)event;
        if (e->event != b->banner) return false;
        if (e->detail != XCB_NOTIFY_DETAIL_INFERIOR) {
            b->over = b->touched = false;
            wait_again(b, false);
        }
        return true;
    }
    case XCB_BUTTON_RELEASE: {
        xcb_button_release_event_t *e = (void *)event;
        if (e->event != b->banner) return false;
        if (!(event->response_type & 0x80)) b->touched = true; /* a real click, not our own */
        return true;
    }
    }
    return false;
}
