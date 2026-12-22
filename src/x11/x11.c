#define _POSIX_C_SOURCE 200809L
#include "../core/stillo.h"
#include "motion.h"
#include "decor.h"
#include "gestures.h"
#include "xkb-options.h"
#include "switcher.h"
#include "banners.h"
#include "corners.h"
#include "../core/hot-corners.h"
#include <xcb/composite.h>
#include "../core/session.h"
#include "../core/app-profile.h"
#include "../core/profile-style.h"
#include "../core/double-tap.h"
#include <xcb/xinput.h>

#include <X11/keysym.h>
#include <limits.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_keysyms.h>
#include <xcb/shape.h>
#include <gio/gio.h>
#include <glib-unix.h>

enum Atom {
    UTF8, PROTOCOLS, DELETE_WINDOW, TAKE_FOCUS, WM_STATE, CHANGE_STATE, PREVIEW, OPACITY, NORMAL_TYPE, SKIP_TASKBAR, MOTIF_HINTS, BAR_DRAG, MOVE_TO_MONITOR, SUPPORTED, WM_CHECK,
    WM_NAME, CLIENT_LIST, ACTIVE, WIN_TYPE, DOCK, DESKTOP, NET_STATE, FULL,
    MAX_VERT, MAX_HORZ, CLOSE, MOVERESIZE, NUM_DESKTOPS, CURRENT_DESKTOP,
    WIN_DESKTOP, WORKAREA, GEOMETRY, VIEWPORT, HIDDEN, ICON_GEOMETRY, DESKTOP_NAMES, STRUT, WM_PID, FRAME_EXTENTS, NET_FRAME_EXTENTS, DIALOG_TYPE, UTILITY_TYPE, ABOVE, STICKY, SHOW_MENU, ATOM_COUNT
};
static const char *const atom_names[ATOM_COUNT] = {
    "UTF8_STRING", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS",
    "WM_STATE", "WM_CHANGE_STATE", "_STILLO_MINIMIZED_PREVIEW",
    "_NET_WM_WINDOW_OPACITY", "_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_STATE_SKIP_TASKBAR", "_MOTIF_WM_HINTS", "_STILLO_BAR_DRAG", "_STILLO_MOVE_TO_MONITOR", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_WM_NAME",
    "_NET_CLIENT_LIST", "_NET_ACTIVE_WINDOW", "_NET_WM_WINDOW_TYPE",
    "_NET_WM_WINDOW_TYPE_DOCK", "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_STATE",
    "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_CLOSE_WINDOW", "_NET_WM_MOVERESIZE",
    "_NET_NUMBER_OF_DESKTOPS", "_NET_CURRENT_DESKTOP", "_NET_WM_DESKTOP",
    "_NET_WORKAREA", "_NET_DESKTOP_GEOMETRY", "_NET_DESKTOP_VIEWPORT",
    "_NET_WM_STATE_HIDDEN", "_NET_WM_ICON_GEOMETRY", "_NET_DESKTOP_NAMES", "_NET_WM_STRUT_PARTIAL", "_NET_WM_PID",
    "_GTK_FRAME_EXTENTS", "_NET_FRAME_EXTENTS", "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_WINDOW_TYPE_UTILITY",
    "_NET_WM_STATE_ABOVE", "_NET_WM_STATE_STICKY", "_GTK_SHOW_WINDOW_MENU"
};
enum Placement { FLOATING, ZONED, MAXIMIZED, FULLSCREEN };
enum Kind { APPLICATION, PANEL, WALLPAPER };
enum { DRAG_MOVE = 8, DRAG_CANCEL = 11, PANEL_HEIGHT = 36, DOCK_HEIGHT = 64 };
struct Client {
    xcb_window_t id;
    enum Kind kind;
    enum Placement placement, before_fullscreen;
    FgRect rect, floating;
    FgZone zone;
    unsigned workspace;
    bool minimized, away, has_strut, transient;
    bool is_dock;        /* the Stillo dock panel, told when a window covers it */
    int dock_covered;    /* last DockOverlap reach sent: -1 none yet */
    char *app;
    pid_t pid;
    uint32_t strut[12];
    uint32_t frame[4]; /* _GTK_FRAME_EXTENTS: invisible shadow margins left, right, top, bottom */
    FgRect target;     /* the visible rect a snapped or maximized window should fill */
    bool own_shape;    /* the app shapes itself (xeyes, splash screens): leave it alone */
    int shaped_width, shaped_height; /* size of the rounded mask we set, 0 when none */
    bool shaped_top;                 /* whether that mask rounds the top corners too */
    bool decorated;                  /* gets a title bar from us: the app draws no frame of its own */
    char *title;
    FgX11Decor decor;
    char profile[256];               /* STILLO_APP_PROFILE of the app's process, empty when none */
    FgX11Ring ring;                  /* the profile's coloured border, if it has one */
    unsigned pending_unmaps;
    int64_t open_started;
    uint32_t last_opacity;
    FgX11Snapshot snapshot;
    FgX11Motion motion;
    bool pip;                        /* picture in picture: above all, on every workspace, in a corner */
    FgPipCorner pip_corner;
    bool aside;                      /* moved off its monitor by "show desktop"; away as well */
    bool sliding;                    /* on its way there or back: drawn (slide_x, slide_y) from rect */
    int slide_x, slide_y, slide_from_x, slide_from_y, slide_to_x, slide_to_y;
    int64_t slide_start;
    FgRect pip_restore;
    uint64_t used, opened;           /* when it last had focus and when it was managed, for the switcher */
    bool held_offscreen;             /* redirected by the switcher for its previews (no compositor runs) */
    struct Client *next;
};
struct Drag {
    xcb_window_t window;
    int direction, start_x, start_y;
    FgRect start;
};
struct WM {
    xcb_connection_t *c;
    xcb_window_t root, check, focused, restore_focus;
    FgX11Renderer renderer;
    xcb_atom_t atoms[ATOM_COUNT], compositor_selection;
    xcb_key_symbols_t *keys;
    int randr_event;
    FgRect screen, *monitors;
    char **monitor_names; /* RandR monitor names, the output connectors for automatic monitors */
    int num_monitors;
    struct Client *clients;
    struct Drag drag;
    bool super_tap;
    FgDoubleTap double_shift; /* the agent overlay, from raw key events */
    uint8_t xinput_opcode;
    pid_t compositor;
    FgWorkspaces ws;
    FgBindings bindings;
    GSettings *key_prefs, *desktop_prefs;
    xcb_window_t preview;
    uint32_t accent; /* the color theme's, for the preview */
    FgZone preview_zone;
    bool has_shape;
    FgSession *restore;
    GSettings *interface_prefs;
    struct Client *bar_press;      /* the client whose title bar button is held */
    xcb_window_t last_click;       /* title bar double clicks */
    FgX11Gestures *gestures;       /* trackpad swipes and pointer preferences */
    FgX11Corners *corners;         /* hot corners */
    xcb_window_t aside_focus;      /* had the keyboard when it moved aside */
    FgX11Banners *banners;         /* notification banners the pointer rests on */
    uint32_t last_click_time;
    struct Client *bar_hold;       /* pressed on a title bar: becomes a move once the pointer travels */
    int hold_x, hold_y;
    uint32_t hold_time;
    xcb_window_t menu_window;      /* whose window menu stillo-window-menu shows */
    guint menu_source;
    FgX11Switcher *switcher;       /* the Alt+Tab panel while its keys are held */
    uint64_t focus_count, manage_count;
};

static void start_compositor(struct WM *wm, int screen)
{
    char name[32];
    snprintf(name, sizeof(name), "_NET_WM_CM_S%d", screen);
    xcb_intern_atom_reply_t *atom = xcb_intern_atom_reply(wm->c,
            xcb_intern_atom(wm->c, false, (uint16_t)strlen(name), name), NULL);
    if (!atom) return;
    wm->compositor_selection = atom->atom;
    xcb_get_selection_owner_reply_t *owner = xcb_get_selection_owner_reply(wm->c,
            xcb_get_selection_owner(wm->c, atom->atom), NULL);
    free(atom);
    bool available = owner && owner->owner == XCB_NONE;
    free(owner);
    if (!available) return;
    pid_t parent = getpid();
    wm->compositor = fork();
    if (wm->compositor == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(1);
        execlp("xcompmgr", "xcompmgr", "-n", (char *)NULL);
        perror("Stillo: optional xcompmgr");
        _exit(127);
    }
}

static struct Client *client_for(struct WM *wm, xcb_window_t id)
{
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->id == id) return c;
    return NULL;
}

static void property(struct WM *wm, xcb_window_t window, enum Atom key,
                     xcb_atom_t type, uint32_t count, const uint32_t *values)
{
    xcb_change_property(wm->c, XCB_PROP_MODE_REPLACE, window, wm->atoms[key],
                        type, 32, count, values);
}

static bool contains_atom(struct WM *wm, xcb_window_t window, enum Atom key, enum Atom wanted)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c,
        xcb_get_property(wm->c, false, window, wm->atoms[key], XCB_ATOM_ATOM, 0, 256), NULL);
    bool found = false;
    if (r && r->format == 32) {
        const xcb_atom_t *items = xcb_get_property_value(r);
        for (uint32_t i = 0; i < r->value_len; ++i)
            if (items[i] == wm->atoms[wanted]) { found = true; break; }
    }
    free(r);
    return found;
}

static FgRect monitor_at(const struct WM *wm, int x, int y)
{
    FgRect selected = wm->screen;
    int64_t closest = INT64_MAX;
    for (int i = 0; i < wm->num_monitors; ++i) {
        FgRect r = wm->monitors[i];
        int dx = x < r.x ? r.x - x : (x >= r.x + r.width ? x - (r.x + r.width - 1) : 0);
        int dy = y < r.y ? r.y - y : (y >= r.y + r.height ? y - (r.y + r.height - 1) : 0);
        int64_t distance = (int64_t)dx * dx + (int64_t)dy * dy;
        if (distance < closest) {
            closest = distance;
            selected = r;
        }
    }
    return selected;
}

static bool overlaps(int a0, int a1, int b0, int b1)
{
    return a0 <= b1 && b0 <= a1;
}

/* Panels reserve space with _NET_WM_STRUT_PARTIAL. Without any, keep the historic
 * bar and bottom dock heights so older shells still leave room. */
static FgRect work_area(const struct WM *wm, FgRect r)
{
    bool any = false;
    int left = r.x, top = r.y, right = r.x + r.width, bottom = r.y + r.height;
    for (const struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind != PANEL || !c->has_strut) continue;
        any = true;
        const uint32_t *s = c->strut;
        int sw = wm->screen.width, sh = wm->screen.height;
        if (s[0] && overlaps((int)s[4], (int)s[5], r.y, r.y + r.height - 1))
            left = left > (int)s[0] ? left : (int)s[0];
        if (s[1] && overlaps((int)s[6], (int)s[7], r.y, r.y + r.height - 1))
            right = right < sw - (int)s[1] ? right : sw - (int)s[1];
        if (s[2] && overlaps((int)s[8], (int)s[9], r.x, r.x + r.width - 1))
            top = top > (int)s[2] ? top : (int)s[2];
        if (s[3] && overlaps((int)s[10], (int)s[11], r.x, r.x + r.width - 1))
            bottom = bottom < sh - (int)s[3] ? bottom : sh - (int)s[3];
    }
    if (!any) {
        if (r.height > PANEL_HEIGHT + DOCK_HEIGHT) {
            r.y += PANEL_HEIGHT;
            r.height -= PANEL_HEIGHT + DOCK_HEIGHT;
        }
        return r;
    }
    if (right - left < r.width / 3 || bottom - top < r.height / 3) return r;
    return (FgRect){left, top, right - left, bottom - top};
}

static void read_strut(struct WM *wm, struct Client *c)
{
    c->has_strut = false;
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[STRUT], XCB_ATOM_CARDINAL, 0, 12), NULL);
    if (r && r->format == 32 && r->value_len == 12) {
        memcpy(c->strut, xcb_get_property_value(r), sizeof(c->strut));
        c->has_strut = true;
    }
    free(r);
}

/* GTK draws rounded corners and shadows itself once the WM honours _GTK_FRAME_EXTENTS. */
static void read_frame(struct WM *wm, struct Client *c)
{
    memset(c->frame, 0, sizeof(c->frame));
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[FRAME_EXTENTS], XCB_ATOM_CARDINAL, 0, 4), NULL);
    if (r && r->format == 32 && r->value_len == 4)
        memcpy(c->frame, xcb_get_property_value(r), sizeof(c->frame));
    free(r);
}

enum { CORNER_RADIUS = 10 };

/* Apps that draw their own frame (GTK with _GTK_FRAME_EXTENTS) round themselves. Everything else
 * that floats gets a 10px rounded bounding shape; snapped, maximized and fullscreen windows stay square. */
static bool shows_bar(const struct Client *c)
{
    return c->decorated && c->placement != FULLSCREEN;
}

static void round_corners(struct WM *wm, struct Client *c)
{
    if (!wm->has_shape || c->kind != APPLICATION || c->own_shape) return;
    bool csd = c->frame[0] || c->frame[1] || c->frame[2] || c->frame[3];
    int w = c->rect.width, h = c->rect.height, r = CORNER_RADIUS;
    bool round = c->placement == FLOATING && !csd && w > 4 * r && h > 4 * r;
    if (!round) {
        if (c->shaped_width) xcb_shape_mask(wm->c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, c->id, 0, 0, XCB_NONE);
        c->shaped_width = c->shaped_height = 0;
        return;
    }
    bool top = !shows_bar(c); /* under a title bar only the bottom corners are the window's own */
    if (c->shaped_width == w && c->shaped_height == h && c->shaped_top == top) return;
    xcb_rectangle_t rows[2 * CORNER_RADIUS + 1];
    int n = 0;
    for (int y = 0; y < r; ++y) {
        int inset = 0; /* first pixel whose centre lies inside the corner circle */
        while (inset < r && (2 * r - 2 * inset - 1) * (2 * r - 2 * inset - 1) +
                            (2 * r - 2 * y - 1) * (2 * r - 2 * y - 1) > 4 * r * r)
            ++inset;
        if (top) rows[n++] = (xcb_rectangle_t){(int16_t)inset, (int16_t)y, (uint16_t)(w - 2 * inset), 1};
        rows[n++] = (xcb_rectangle_t){(int16_t)inset, (int16_t)(h - 1 - y), (uint16_t)(w - 2 * inset), 1};
    }
    rows[n++] = (xcb_rectangle_t){0, (int16_t)(top ? r : 0), (uint16_t)w, (uint16_t)(h - (top ? 2 * r : r))};
    xcb_shape_rectangles(wm->c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, XCB_CLIP_ORDERING_UNSORTED,
                         c->id, 0, 0, (uint32_t)n, rows);
    c->shaped_width = w;
    c->shaped_height = h;
    c->shaped_top = top;
}

/* ---- Title bars for apps without their own frame ---- */

static void read_title(struct WM *wm, struct Client *c)
{
    free(c->title);
    c->title = NULL;
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id,
        wm->atoms[WM_NAME], wm->atoms[UTF8], 0, 256), NULL);
    if (!r || !r->value_len) {
        free(r);
        r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id, XCB_ATOM_WM_NAME,
            XCB_GET_PROPERTY_TYPE_ANY, 0, 256), NULL);
    }
    if (r && r->format == 8 && r->value_len) {
        char *text = g_strndup(xcb_get_property_value(r), r->value_len);
        /* WM_NAME may be Latin-1; show what is valid UTF-8 rather than nothing. */
        c->title = g_utf8_make_valid(text, -1);
        g_free(text);
    }
    free(r);
}

static void read_decorated(struct WM *wm, struct Client *c)
{
    bool csd = c->frame[0] || c->frame[1] || c->frame[2] || c->frame[3];
    bool wanted = c->kind == APPLICATION && !csd && !c->own_shape;
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id,
        wm->atoms[MOTIF_HINTS], wm->atoms[MOTIF_HINTS], 0, 5), NULL);
    if (r && r->format == 32 && r->value_len >= 3) { /* flags, functions, decorations */
        const uint32_t *hints = xcb_get_property_value(r);
        if ((hints[0] & 2) && hints[2] == 0) wanted = false;
    }
    free(r);
    r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id, wm->atoms[WIN_TYPE],
        XCB_ATOM_ATOM, 0, 1), NULL);
    if (r && r->format == 32 && r->value_len) {
        xcb_atom_t type = *(xcb_atom_t *)xcb_get_property_value(r);
        if (type != wm->atoms[NORMAL_TYPE] && type != wm->atoms[DIALOG_TYPE] && type != wm->atoms[UTILITY_TYPE])
            wanted = false; /* splash screens, toolbars, notifications and the like */
    }
    free(r);
    if (wanted && !c->decor.bar) fg_x11_decor_create(&c->decor);
    if (!wanted && c->decor.bar) fg_x11_decor_destroy(&c->decor);
    c->decorated = wanted;
    uint32_t extents[] = {0, 0, wanted ? FG_DECOR_HEIGHT : 0, 0};
    property(wm, c->id, NET_FRAME_EXTENTS, XCB_ATOM_CARDINAL, 4, extents);
}

static void draw_bar(struct WM *wm, struct Client *c)
{
    if (c && c->decor.shown)
        fg_x11_decor_draw(&c->decor, c->title, wm->focused == c->id, c->placement == MAXIMIZED);
}

/* A window of an app profile with a border colour gets a thin line around its visible frame: outside
 * while it floats, along the inside when it fills a zone or the screen, none in fullscreen. */
static void sync_ring(struct WM *wm, struct Client *c)
{
    uint32_t color = 0;
    bool wanted = c->profile[0] && c->kind == APPLICATION && !c->minimized && !c->away &&
                  c->placement != FULLSCREEN && fg_profile_border(c->profile, &color);
    if (!wanted && !c->ring.window) return;
    FgRect visible = {c->rect.x + (int)c->frame[0], c->rect.y + (int)c->frame[2],
                      c->rect.width - (int)(c->frame[0] + c->frame[1]), c->rect.height - (int)(c->frame[2] + c->frame[3])};
    if (shows_bar(c)) {
        visible.y -= FG_DECOR_HEIGHT;
        visible.height += FG_DECOR_HEIGHT;
    }
    fg_x11_ring_place(&c->ring, visible, wanted, color, c->placement == FLOATING ? CORNER_RADIUS : 0,
                      c->placement != FLOATING);
    if (!c->ring.shown) return;
    /* Above the app, and above its title bar once sync_bar has put that directly above the app. */
    uint32_t order[] = {c->id, XCB_STACK_MODE_ABOVE};
    xcb_configure_window(wm->c, c->ring.window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
}

/* The bar follows its window: same workspace, same visibility, directly above it in the stack. */
static void sync_bar(struct WM *wm, struct Client *c)
{
    sync_ring(wm, c);
    if (!c->decor.bar) return;
    bool visible = shows_bar(c) && !c->minimized && !c->away;
    bool was = c->decor.shown;
    FgRect before = c->decor.box;
    fg_x11_decor_place(&c->decor, c->rect, visible, c->placement == FLOATING);
    if (!visible) return;
    uint32_t order[] = {c->id, XCB_STACK_MODE_ABOVE};
    xcb_configure_window(wm->c, c->decor.bar, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
    if (!was || before.width != c->decor.box.width) draw_bar(wm, c);
}

static void restack_bars(struct WM *wm)
{
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->decor.shown) {
            uint32_t order[] = {c->id, XCB_STACK_MODE_ABOVE};
            xcb_configure_window(wm->c, c->decor.bar, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
        }
        if (c->ring.shown) {
            uint32_t order[] = {c->decor.shown ? c->decor.bar : c->id, XCB_STACK_MODE_ABOVE};
            xcb_configure_window(wm->c, c->ring.window, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
        }
    }
}

static struct Client *client_for_bar(struct WM *wm, xcb_window_t id)
{
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->decor.bar && c->decor.bar == id) return c;
    return NULL;
}

/* The panel and new windows are raised over what is there, so the corners follow every restack. */
static void restack_corners(struct WM *wm)
{
    if (!fg_x11_corners_count(wm->corners)) return;
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm->c, xcb_query_tree(wm->c, wm->root), NULL);
    if (!tree) return;
    const xcb_window_t *ids = xcb_query_tree_children(tree);
    for (int i = xcb_query_tree_children_length(tree) - 1; i >= 0; --i) {
        bool ours = false;
        for (struct Client *c = wm->clients; c && !ours; c = c->next)
            ours = c->id == ids[i] ? !c->minimized : (c->decor.shown && c->decor.bar == ids[i]) ||
                                                     (c->ring.shown && c->ring.window == ids[i]);
        if (!ours) continue;
        fg_x11_corners_stack(wm->corners, ids[i]);
        break;
    }
    free(tree);
}

static void arrange_corners(struct WM *wm)
{
    fg_x11_corners_arrange(wm->corners, wm->monitors, wm->num_monitors);
    restack_corners(wm);
    xcb_flush(wm->c);
}

static int clamp(int value, int lo, int hi)
{
    return value < lo ? lo : (value > hi ? hi : value);
}

static void set_rect(struct WM *wm, struct Client *c, FgRect r)
{
    if (c->placement != FLOATING) {
        /* Snapped and maximized windows fill the area with their visible part; shadows spill over. */
        c->target = r;
        if (shows_bar(c)) { r.y += FG_DECOR_HEIGHT; r.height -= FG_DECOR_HEIGHT; }
        r.x -= (int)c->frame[0];
        r.y -= (int)c->frame[2];
        r.width += (int)(c->frame[0] + c->frame[1]);
        r.height += (int)(c->frame[2] + c->frame[3]);
    }
    r.width = clamp(r.width, 1, UINT16_MAX);
    r.height = clamp(r.height, 1, UINT16_MAX);
    uint32_t v[] = {(uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height, 0};
    xcb_configure_window(wm->c, c->id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
        XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_BORDER_WIDTH, v);
    c->rect = r;
    round_corners(wm, c);
    sync_bar(wm, c);
}

static void stack(struct WM *wm, xcb_window_t id, uint32_t mode)
{
    if (mode == XCB_STACK_MODE_ABOVE) {
        /* Raise within the managed stack, leaving unmapped apps, native popup
           menus and an already raised override-redirect locker in place. */
        xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm->c, xcb_query_tree(wm->c, wm->root), NULL);
        if (!tree) return;
        const xcb_window_t *ids = xcb_query_tree_children(tree);
        xcb_window_t top = XCB_NONE;
        for (int i = xcb_query_tree_children_length(tree) - 1; i >= 0; --i) {
            struct Client *other = client_for(wm, ids[i]);
            if (other && !other->minimized && other->id != id) { top = other->id; break; }
        }
        free(tree);
        if (top) {
            uint32_t values[] = {top, XCB_STACK_MODE_ABOVE};
            xcb_configure_window(wm->c, id, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, values);
            return;
        }
        mode = XCB_STACK_MODE_BELOW;
    }
    xcb_configure_window(wm->c, id, XCB_CONFIG_WINDOW_STACK_MODE, &mode);
}

static void restack_shell(struct WM *wm)
{
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind == WALLPAPER) stack(wm, c->id, XCB_STACK_MODE_BELOW);
        if (c->kind == PANEL) stack(wm, c->id, XCB_STACK_MODE_ABOVE);
    }
    struct Client *focused = client_for(wm, wm->focused);
    if (focused && focused->placement == FULLSCREEN) stack(wm, focused->id, XCB_STACK_MODE_ABOVE);
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->pip && !c->minimized && !c->away) stack(wm, c->id, XCB_STACK_MODE_ABOVE);
    restack_bars(wm);
    restack_corners(wm);
}

static void publish_state(struct WM *wm, struct Client *c)
{
    /* Preserve taskbar, pager and other application-owned hints. */
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[NET_STATE], XCB_ATOM_ATOM, 0, 256), NULL);
    xcb_atom_t states[262];
    unsigned count = 0;
    if (r && r->format == 32) {
        const xcb_atom_t *existing = xcb_get_property_value(r);
        for (unsigned i = 0; i < r->value_len; ++i) {
            xcb_atom_t a = existing[i];
            if (a != wm->atoms[HIDDEN] && a != wm->atoms[FULL] && a != wm->atoms[ABOVE] && a != wm->atoms[STICKY] &&
                a != wm->atoms[MAX_VERT] && a != wm->atoms[MAX_HORZ] && count < 255) states[count++] = a;
        }
    }
    free(r);
    if (c->placement == FULLSCREEN) states[count++] = wm->atoms[FULL];
    if (c->placement == MAXIMIZED) {
        states[count++] = wm->atoms[MAX_HORZ];
        states[count++] = wm->atoms[MAX_VERT];
    }
    if (c->minimized) states[count++] = wm->atoms[HIDDEN];
    if (c->pip) {
        states[count++] = wm->atoms[ABOVE];
        states[count++] = wm->atoms[STICKY];
    }
    property(wm, c->id, NET_STATE, XCB_ATOM_ATOM, count, states);
    uint32_t icccm[] = {c->minimized ? XCB_ICCCM_WM_STATE_ICONIC : XCB_ICCCM_WM_STATE_NORMAL, XCB_NONE};
    property(wm, c->id, WM_STATE, wm->atoms[WM_STATE], 2, icccm);
    sync_bar(wm, c);
    draw_bar(wm, c);
}

/* ---- Picture in picture ---- */

/* What the person sees of a window: without GTK's invisible shadow margins, with our title bar. */
static FgRect visible_rect(const struct Client *c, FgRect r)
{
    r.x += (int)c->frame[0];
    r.y += (int)c->frame[2];
    r.width -= (int)(c->frame[0] + c->frame[1]);
    r.height -= (int)(c->frame[2] + c->frame[3]);
    if (shows_bar(c)) { r.y -= FG_DECOR_HEIGHT; r.height += FG_DECOR_HEIGHT; }
    return r;
}

static FgRect window_rect(const struct Client *c, FgRect v)
{
    if (shows_bar(c)) { v.y += FG_DECOR_HEIGHT; v.height -= FG_DECOR_HEIGHT; }
    v.x -= (int)c->frame[0];
    v.y -= (int)c->frame[2];
    v.width += (int)(c->frame[0] + c->frame[1]);
    v.height += (int)(c->frame[2] + c->frame[3]);
    return v;
}

static FgRect pip_area(struct WM *wm, FgRect v)
{
    return work_area(wm, monitor_at(wm, v.x + v.width / 2, v.y + v.height / 2));
}

/* Keep a picture-in-picture window of the given visible size against its corner. */
static void pip_anchor(struct WM *wm, struct Client *c, int width, int height)
{
    FgRect v = visible_rect(c, c->rect);
    set_rect(wm, c, window_rect(c, fg_pip_anchor(pip_area(wm, v), width, height, c->pip_corner)));
}

static void place(struct WM *wm, struct Client *c, enum Placement how, FgRect monitor);

/* shrink: a window the person pins shrinks into the corner; a browser's own player keeps its size. */
static void pip_enter(struct WM *wm, struct Client *c, bool shrink)
{
    if (c->pip || c->kind != APPLICATION) return;
    if (c->placement != FLOATING) place(wm, c, FLOATING, monitor_at(wm, c->rect.x + c->rect.width / 2,
                                                                     c->rect.y + c->rect.height / 2));
    if (wm->drag.window == c->id) {
        wm->drag.window = XCB_NONE;
        xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    }
    c->pip_restore = c->rect;
    fg_workspace_forget(&wm->ws, c);
    c->workspace = FG_WORKSPACE_ALL;
    property(wm, c->id, WIN_DESKTOP, XCB_ATOM_CARDINAL, 1, &c->workspace);
    c->pip = true;
    c->pip_corner = FG_PIP_BOTTOM_RIGHT;
    FgRect v = visible_rect(c, c->rect);
    int width = v.width, height = v.height;
    if (shrink) fg_pip_size(pip_area(wm, v), v.width, v.height, &width, &height);
    pip_anchor(wm, c, width, height);
    publish_state(wm, c);
    restack_shell(wm);
}

static void pip_leave(struct WM *wm, struct Client *c)
{
    if (!c->pip) return;
    c->pip = false;
    c->workspace = wm->ws.current;
    property(wm, c->id, WIN_DESKTOP, XCB_ATOM_CARDINAL, 1, &c->workspace);
    FgRect back = c->pip_restore;
    /* Come back on the display the small window was on, where the person is looking. */
    FgRect here = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
    FgRect there = monitor_at(wm, back.x + back.width / 2, back.y + back.height / 2);
    if (here.x != there.x || here.y != there.y) {
        FgRect area = work_area(wm, here);
        back.x = area.x + (area.width > back.width ? (area.width - back.width) / 2 : 0);
        back.y = area.y + (area.height > back.height ? (area.height - back.height) / 2 : 0);
    }
    set_rect(wm, c, back);
    if (wm->focused == c->id) fg_workspace_remember(&wm->ws, c->workspace, c);
    publish_state(wm, c);
    restack_shell(wm);
}

/* After a move or resize: snap to the nearest corner of the display it was left on. */
static void pip_settle(struct WM *wm, struct Client *c)
{
    FgRect v = visible_rect(c, c->rect);
    c->pip_corner = fg_pip_nearest(pip_area(wm, v), v);
    pip_anchor(wm, c, v.width, v.height);
}

static void place(struct WM *wm, struct Client *c, enum Placement how, FgRect monitor)
{
    if (c->pip && how != FLOATING) pip_leave(wm, c);
    if (c->placement == FLOATING && how == FLOATING) return;
    if (c->placement == FLOATING && how != FLOATING) c->floating = c->rect;
    if (how == FULLSCREEN && c->placement != FULLSCREEN) c->before_fullscreen = c->placement;
    c->placement = how;
    FgRect area = work_area(wm, monitor), r = c->floating;
    switch (how) {
    case FULLSCREEN: r = monitor; break;
    case MAXIMIZED: r = area; break;
    case ZONED: r = fg_zone_rect(area, c->zone); break;
    case FLOATING: break;
    }
    set_rect(wm, c, r);
    publish_state(wm, c);
    restack_shell(wm);
}

static void bring_back(struct WM *wm, int only, bool animate, bool refocus);

static void update_outputs(struct WM *wm)
{
    int before = wm->num_monitors;
    g_autofree FgRect *old = g_memdup2(wm->monitors, sizeof(*old) * (size_t)before);
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(wm->c, xcb_get_geometry(wm->c, wm->root), NULL);
    if (g) { wm->screen = (FgRect){0, 0, g->width, g->height}; free(g); }
    if (wm->randr_event) {
        xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(wm->c,
            xcb_randr_get_monitors(wm->c, wm->root, true), NULL);
        if (r) {
            xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r);
            FgRect *monitors = calloc((size_t)it.rem, sizeof(*monitors));
            char **names = calloc((size_t)it.rem + 1, sizeof(*names));
            if ((monitors && names) || !it.rem) {
                free(wm->monitors);
                g_strfreev(wm->monitor_names);
                wm->monitors = monitors;
                wm->monitor_names = names;
                wm->num_monitors = 0;
                for (; it.rem; xcb_randr_monitor_info_next(&it)) {
                    const xcb_randr_monitor_info_t *m = it.data;
                    if (!m->width || !m->height) continue;
                    xcb_get_atom_name_reply_t *n = xcb_get_atom_name_reply(wm->c, xcb_get_atom_name(wm->c, m->name), NULL);
                    if (names) names[wm->num_monitors] = n ? g_strndup(xcb_get_atom_name_name(n),
                                                                       xcb_get_atom_name_name_length(n)) : g_strdup("");
                    free(n);
                    wm->monitors[wm->num_monitors++] = (FgRect){m->x, m->y, m->width, m->height};
                }
                /* Every dock hears the state again for the new layout. */
                for (struct Client *c = wm->clients; c; c = c->next) c->dock_covered = -1;
            } else {
                free(monitors);
                free(names);
            }
            free(r);
        }
    }
    FgRect area = work_area(wm, wm->screen);
    uint32_t work[] = {area.x, area.y, area.width, area.height};
    uint32_t size[] = {wm->screen.width, wm->screen.height};
    property(wm, wm->root, WORKAREA, XCB_ATOM_CARDINAL, 4, work);
    property(wm, wm->root, GEOMETRY, XCB_ATOM_CARDINAL, 2, size);
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind != APPLICATION) continue;
        FgRect m = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
        if (c->pip) {
            FgRect v = visible_rect(c, c->rect);
            pip_anchor(wm, c, v.width, v.height);
        } else if (c->placement != FLOATING) {
            place(wm, c, c->placement, m);
        } else if (c->rect.x >= m.x + m.width || c->rect.x + c->rect.width <= m.x ||
                   c->rect.y >= m.y + m.height || c->rect.y + c->rect.height <= m.y) {
            FgRect r = c->rect;
            r.x = m.x; r.y = work_area(wm, m).y;
            set_rect(wm, c, r);
        }
    }
    /* Only for another layout: this also runs for new struts, colours or mode lists. */
    if (before != wm->num_monitors || (before && memcmp(old, wm->monitors, sizeof(*old) * (size_t)before))) {
        bring_back(wm, -1, false, true);
        arrange_corners(wm);
    }
}

static void publish_clients(struct WM *wm)
{
    unsigned count = 0;
    for (struct Client *c = wm->clients; c; c = c->next) ++count;
    xcb_window_t *ids = count ? malloc(sizeof(*ids) * count) : NULL;
    if (count && !ids) return;
    unsigned i = 0;
    for (struct Client *c = wm->clients; c; c = c->next)
        ids[i++] = c->id;
    property(wm, wm->root, CLIENT_LIST, XCB_ATOM_WINDOW, count, ids);
    free(ids);
}

static void protocol(struct WM *wm, xcb_window_t window, enum Atom atom, uint32_t time)
{
    xcb_client_message_event_t m = {.response_type = XCB_CLIENT_MESSAGE, .format = 32,
        .window = window, .type = wm->atoms[PROTOCOLS], .data.data32 = {wm->atoms[atom], time}};
    xcb_send_event(wm->c, false, window, XCB_EVENT_MASK_NO_EVENT, (const char *)&m);
}

static void focus(struct WM *wm, struct Client *c, uint32_t time)
{
    if (!c || c->kind != APPLICATION || c->minimized || c->away) return;
    wm->restore_focus = XCB_NONE;
    xcb_icccm_wm_hints_t hints;
    bool accepts_input = !xcb_icccm_get_wm_hints_reply(wm->c, xcb_icccm_get_wm_hints(wm->c, c->id), &hints, NULL)
                      || !(hints.flags & XCB_ICCCM_WM_HINT_INPUT) || hints.input;
    if (accepts_input) xcb_set_input_focus(wm->c, XCB_INPUT_FOCUS_POINTER_ROOT, c->id, time);
    if (contains_atom(wm, c->id, PROTOCOLS, TAKE_FOCUS)) protocol(wm, c->id, TAKE_FOCUS, time);
    struct Client *previous = wm->focused != c->id ? client_for(wm, wm->focused) : NULL;
    wm->focused = c->id;
    c->used = ++wm->focus_count;
    draw_bar(wm, previous);
    draw_bar(wm, c);
    if (c->workspace != FG_WORKSPACE_ALL) fg_workspace_remember(&wm->ws, c->workspace, c);
    property(wm, wm->root, ACTIVE, XCB_ATOM_WINDOW, 1, &c->id);
    stack(wm, c->id, XCB_STACK_MODE_ABOVE);
    restack_shell(wm);
}

static void focus_remaining(struct WM *wm, xcb_window_t departed)
{
    if (wm->focused != departed) return;
    wm->focused = XCB_NONE;
    property(wm, wm->root, ACTIVE, XCB_ATOM_WINDOW, 1, &wm->focused);
    draw_bar(wm, client_for(wm, departed));
    struct Client *next = fg_workspace_recall(&wm->ws, wm->ws.current);
    if (next && (next->id == departed || next->minimized || next->away)) next = NULL;
    for (struct Client *c = wm->clients; c && !next; c = c->next)
        if (c->kind == APPLICATION && !c->minimized && !c->away && c->id != departed) next = c;
    /* Prefer the most recently stacked candidate when nothing was remembered. */
    if (next && next != fg_workspace_recall(&wm->ws, wm->ws.current))
        for (struct Client *c = next->next; c; c = c->next)
            if (c->kind == APPLICATION && !c->minimized && !c->away && c->id != departed) next = c;
    if (next) focus(wm, next, XCB_CURRENT_TIME);
    else xcb_set_input_focus(wm->c, XCB_INPUT_FOCUS_POINTER_ROOT, wm->root, XCB_CURRENT_TIME);
}

static FgRect dock_target(struct WM *wm, struct Client *c)
{
    FgRect m = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
    int x = m.x + m.width/2, y = m.y + m.height - DOCK_HEIGHT/2;
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[ICON_GEOMETRY], XCB_ATOM_CARDINAL, 0, 4), NULL);
    if (r && r->format == 32 && r->value_len == 4) {
        const uint32_t *p = xcb_get_property_value(r);
        if (p[2] > 0 && p[2] <= 1024 && p[3] > 0 && p[3] <= 1024) {
            x = (int16_t)p[0] + (int)p[2]/2;
            y = (int16_t)p[1] + (int)p[3]/2;
        }
    }
    free(r);
    double scale = 48.0 / (c->rect.width > c->rect.height ? c->rect.width : c->rect.height);
    if (scale > 1) scale = 1;
    int w = clamp((int)(c->rect.width * scale), 1, 48);
    int h = clamp((int)(c->rect.height * scale), 1, 48);
    return (FgRect){x-w/2, y-h/2, w, h};
}

static bool read_opacity(struct WM *wm, struct Client *c, uint32_t *value)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[OPACITY], XCB_GET_PROPERTY_TYPE_ANY, 0, 1), NULL);
    bool present = r && r->type != XCB_NONE;
    *value = present && r->format == 32 && r->value_len ? *(uint32_t *)xcb_get_property_value(r) : 0;
    free(r);
    return present;
}

static void begin_opening(struct WM *wm, struct Client *c)
{
    if (!wm->compositor_selection || !fg_motion_enabled() || contains_atom(wm, c->id, NET_STATE, SKIP_TASKBAR)) return;
    xcb_get_property_reply_t *type = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        c->id, wm->atoms[WIN_TYPE], XCB_ATOM_ATOM, 0, 1), NULL);
    bool ordinary = type && (!type->value_len || (type->format == 32 &&
        *(xcb_atom_t *)xcb_get_property_value(type) == wm->atoms[NORMAL_TYPE]));
    free(type);
    uint32_t value;
    if (!ordinary || read_opacity(wm, c, &value)) return;
    xcb_get_selection_owner_reply_t *owner = xcb_get_selection_owner_reply(wm->c,
        xcb_get_selection_owner(wm->c, wm->compositor_selection), NULL);
    bool composited = owner && owner->owner;
    free(owner);
    if (!composited) return;
    c->open_started = fg_x11_milliseconds();
    c->last_opacity = UINT32_MAX / 8;
    property(wm, c->id, OPACITY, XCB_ATOM_CARDINAL, 1, &c->last_opacity);
    if (c->decor.bar) property(wm, c->decor.bar, OPACITY, XCB_ATOM_CARDINAL, 1, &c->last_opacity);
}

static bool advance_opening(struct WM *wm, struct Client *c, int64_t now, bool immediate)
{
    if (!c->open_started) return false;
    uint32_t current;
    /* Stop if the client starts managing its own opacity during the fade. */
    if (!read_opacity(wm, c, &current) || current != c->last_opacity) {
        c->open_started = 0;
        if (c->decor.bar) xcb_delete_property(wm->c, c->decor.bar, wm->atoms[OPACITY]);
        return false;
    }
    double t = (double)(now - c->open_started) / 144;
    if (t >= 1 || immediate || !fg_motion_enabled()) {
        xcb_delete_property(wm->c, c->id, wm->atoms[OPACITY]);
        if (c->decor.bar) xcb_delete_property(wm->c, c->decor.bar, wm->atoms[OPACITY]);
        c->open_started = 0;
        return false;
    }
    t = 1 - (1-t)*(1-t);
    c->last_opacity = (uint32_t)((0.125 + 0.875*t) * UINT32_MAX);
    property(wm, c->id, OPACITY, XCB_ATOM_CARDINAL, 1, &c->last_opacity);
    if (c->decor.bar) property(wm, c->decor.bar, OPACITY, XCB_ATOM_CARDINAL, 1, &c->last_opacity);
    return true;
}

/* ---- Show desktop ----
 * Windows slide off the side of their monitor and are then unmapped, like those of another workspace, so the
 * wallpaper and its widgets can be used. rect stays the place they come back to. */

static void slide_draw(struct WM *wm, struct Client *c, int x, int y)
{
    c->slide_x = x;
    c->slide_y = y;
    const struct { xcb_window_t id; bool shown; FgRect box; } parts[] = {
        {c->id, true, c->rect}, {c->decor.bar, c->decor.bar && c->decor.shown, c->decor.box}};
    for (int i = 0; i < 2; ++i) {
        if (!parts[i].shown) continue;
        uint32_t at[] = {(uint32_t)(parts[i].box.x + x), (uint32_t)(parts[i].box.y + y)};
        xcb_configure_window(wm->c, parts[i].id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, at);
    }
}

/* Ends a slide where it was going. */
static void slide_settle(struct WM *wm, struct Client *c)
{
    if (!c->sliding) return;
    c->sliding = false;
    if (c->aside) {
        ++c->pending_unmaps;
        xcb_unmap_window(wm->c, c->id);
    }
    slide_draw(wm, c, 0, 0);
    sync_bar(wm, c);
}

static bool slide_advance(struct WM *wm, struct Client *c, int64_t now, bool immediate)
{
    if (!c->sliding) return false;
    if (immediate || now - c->slide_start >= FG_ASIDE_MS || !fg_motion_enabled()) {
        slide_settle(wm, c);
        return false;
    }
    double t = fg_aside_progress(now - c->slide_start);
    slide_draw(wm, c, c->slide_from_x + (int)((c->slide_to_x - c->slide_from_x) * t),
               c->slide_from_y + (int)((c->slide_to_y - c->slide_from_y) * t));
    return true;
}

static void slide(struct WM *wm, struct Client *c, bool aside, bool animate)
{
    int dx = 0, dy = 0;
    FgRect monitor = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
    bool moves = animate && fg_motion_enabled() &&
                 fg_aside_offset(c->rect, monitor, wm->monitors, wm->num_monitors, &dx, &dy);
    bool turning = c->sliding;
    advance_opening(wm, c, 0, true);
    if (aside && !turning) fg_x11_take_snapshot(&wm->renderer, &c->snapshot, c->id, c->rect); /* for Alt+Tab */
    c->slide_from_x = turning ? c->slide_x : aside ? 0 : dx;
    c->slide_from_y = turning ? c->slide_y : aside ? 0 : dy;
    c->slide_to_x = aside ? dx : 0;
    c->slide_to_y = aside ? dy : 0;
    c->slide_start = fg_x11_milliseconds();
    c->aside = c->away = aside;
    c->sliding = true;
    /* The line around a profile's window is not carried along; it goes first and comes back last. */
    if (aside && c->ring.shown) sync_ring(wm, c);
    if (!aside) {
        if (moves) slide_draw(wm, c, c->slide_from_x, c->slide_from_y);
        if (!turning) xcb_map_window(wm->c, c->id);
        sync_bar(wm, c);
        fg_x11_drop_snapshot(&wm->renderer, &c->snapshot);
    }
    if (moves) slide_draw(wm, c, c->slide_from_x, c->slide_from_y);
    else slide_settle(wm, c);
}

static int client_monitor(const struct WM *wm, const struct Client *c);

/* only: a monitor's index, or -1 for all of them. */
static void bring_back(struct WM *wm, int only, bool animate, bool refocus)
{
    struct Client *back = NULL;
    bool any = false;
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (!c->aside || (only >= 0 && client_monitor(wm, c) != only)) continue;
        if (!fg_workspace_shows(&wm->ws, c->workspace)) {
            if (only < 0) c->aside = false; /* stays away with its workspace */
            continue;
        }
        slide(wm, c, false, animate);
        if (c->id == wm->aside_focus) back = c;
        any = true;
    }
    if (!any) return;
    if (back) wm->aside_focus = XCB_NONE;
    if (refocus && back) focus(wm, back, XCB_CURRENT_TIME);
    else if (refocus && !wm->focused) focus_remaining(wm, XCB_NONE);
    restack_shell(wm);
}

static void toggle_aside(struct WM *wm, bool one_monitor)
{
    enum { MONITORS_MAX = 16 };
    int shown[MONITORS_MAX] = {0}, aside[MONITORS_MAX] = {0}, only = -1;
    int count = wm->num_monitors < MONITORS_MAX ? wm->num_monitors : MONITORS_MAX;
    if (one_monitor) {
        xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(wm->c, xcb_query_pointer(wm->c, wm->root), NULL);
        if (!p) return;
        FgRect at = {p->root_x, p->root_y, 1, 1};
        only = client_monitor(wm, &(struct Client){.rect = at});
        free(p);
        if (only < 0) return;
    }
    for (struct Client *c = wm->clients; c; c = c->next) {
        int i = c->kind == APPLICATION && !c->minimized && fg_workspace_shows(&wm->ws, c->workspace) ? client_monitor(wm, c) : -1;
        if (i >= 0 && i < count) ++(c->aside ? aside : shown)[i];
    }
    if (!fg_aside_hides(shown, aside, count, only)) {
        bring_back(wm, only, true, true);
        return;
    }
    if (wm->drag.window) {
        wm->drag.window = XCB_NONE;
        xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    }
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind != APPLICATION || c->minimized || c->away) continue;
        int i = client_monitor(wm, c);
        /* A monitor that is already clear keeps what was opened there since. */
        if (i < 0 || i >= count || aside[i] || (only >= 0 && i != only)) continue;
        slide(wm, c, true, true);
    }
    struct Client *left = client_for(wm, wm->focused);
    if (left && left->aside) {
        wm->aside_focus = left->id;
        focus_remaining(wm, left->id);
    }
}

/* The overview shows every window: nothing may be aside once it opens. */
static void toggle_overview(struct WM *wm)
{
    bring_back(wm, -1, false, true);
    xcb_flush(wm->c);
    fg_toggle_overview();
}

static void minimize(struct WM *wm, struct Client *c)
{
    if (!c || c->kind != APPLICATION) return;
    if (c->aside) { /* out of sight already */
        slide_settle(wm, c);
        c->aside = false;
        c->away = !fg_workspace_shows(&wm->ws, c->workspace);
        c->minimized = true;
        if (c->snapshot.pixmap) property(wm, c->id, PREVIEW, XCB_ATOM_PIXMAP, 1, &c->snapshot.pixmap);
        publish_state(wm, c);
        return;
    }
    if (c->minimized) {
        if (c->motion.restoring) fg_x11_end_motion(&wm->renderer, &c->motion);
        if (wm->restore_focus == c->id) wm->restore_focus = XCB_NONE;
        return;
    }
    if (wm->drag.window == c->id) {
        wm->drag.window = XCB_NONE;
        xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    }
    advance_opening(wm, c, 0, true);
    if (c->away) {
        c->minimized = true;
        publish_state(wm, c);
        return;
    }
    fg_x11_take_snapshot(&wm->renderer, &c->snapshot, c->id, c->rect);
    if (c->snapshot.pixmap)
        property(wm, c->id, PREVIEW, XCB_ATOM_PIXMAP, 1, &c->snapshot.pixmap);
    c->minimized = true;
    publish_state(wm, c);
    focus_remaining(wm, c->id);
    if (fg_motion_enabled())
        fg_x11_begin_motion(&wm->renderer, &c->motion, &c->snapshot, c->rect, dock_target(wm, c),
                            wm->focused ? wm->focused : c->id, false);
    ++c->pending_unmaps;
    xcb_unmap_window(wm->c, c->id);
}

static void finish_restore(struct WM *wm, struct Client *c)
{
    c->minimized = false;
    if (wm->restore_focus == c->id) stack(wm, c->id, XCB_STACK_MODE_ABOVE);
    else if (wm->focused) {
        uint32_t order[] = {wm->focused, XCB_STACK_MODE_BELOW};
        xcb_configure_window(wm->c, c->id, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
    }
    xcb_map_window(wm->c, c->id);
    publish_state(wm, c); /* shows the title bar again */
    if (wm->restore_focus == c->id) focus(wm, c, XCB_CURRENT_TIME);
    xcb_delete_property(wm->c, c->id, wm->atoms[PREVIEW]);
    fg_x11_drop_snapshot(&wm->renderer, &c->snapshot);
}

static void switch_workspace(struct WM *wm, unsigned target, uint32_t time);

static void activate(struct WM *wm, struct Client *c, uint32_t time)
{
    if (!c || c->kind != APPLICATION) return;
    if (!fg_workspace_shows(&wm->ws, c->workspace)) switch_workspace(wm, c->workspace, time);
    if (c->aside) bring_back(wm, client_monitor(wm, c), true, false);
    if (!c->minimized) { focus(wm, c, time); return; }
    wm->restore_focus = c->id;
    if (c->motion.restoring) return;
    fg_x11_end_motion(&wm->renderer, &c->motion);
    if (fg_motion_enabled() && fg_x11_begin_motion(&wm->renderer, &c->motion, &c->snapshot,
        dock_target(wm, c), c->rect, wm->focused ? wm->focused : c->id, true)) return;
    finish_restore(wm, c);
}

static bool advance_motions(struct WM *wm, bool immediate)
{
    bool running = false;
    int64_t now = fg_x11_milliseconds();
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (advance_opening(wm, c, now, immediate)) running = true;
        if (slide_advance(wm, c, now, immediate)) running = true;
        if (!c->motion.overlay) continue;
        if (!immediate && fg_motion_enabled() && fg_x11_draw_motion(&wm->renderer, &c->motion, &c->snapshot, now)) {
            running = true;
            continue;
        }
        bool restore = c->motion.restoring;
        if (restore) finish_restore(wm, c);
        fg_x11_end_motion(&wm->renderer, &c->motion);
    }
    return running;
}

static void close_window(struct WM *wm, struct Client *c, uint32_t time)
{
    if (contains_atom(wm, c->id, PROTOCOLS, DELETE_WINDOW)) protocol(wm, c->id, DELETE_WINDOW, time);
    else xcb_kill_client(wm->c, c->id);
}

/* Workspaces. A window on another workspace is unmapped by the manager and marked away. */
static void set_away(struct WM *wm, struct Client *c, bool away)
{
    slide_settle(wm, c);
    if (c->away == away) return;
    c->away = away;
    if (c->minimized) return;
    if (away) {
        if (wm->drag.window == c->id) {
            wm->drag.window = XCB_NONE;
            xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
        }
        advance_opening(wm, c, 0, true);
        ++c->pending_unmaps;
        xcb_unmap_window(wm->c, c->id);
    } else {
        xcb_map_window(wm->c, c->id);
    }
    sync_bar(wm, c);
}

static void publish_workspaces(struct WM *wm)
{
    uint32_t count = wm->ws.count, current = wm->ws.current;
    property(wm, wm->root, NUM_DESKTOPS, XCB_ATOM_CARDINAL, 1, &count);
    property(wm, wm->root, CURRENT_DESKTOP, XCB_ATOM_CARDINAL, 1, &current);
    char names[FG_WORKSPACES_MAX * 16];
    int length = 0;
    for (unsigned i = 0; i < wm->ws.count; ++i)
        length += snprintf(names + length, sizeof(names) - (size_t)length, "Workspace %u", i + 1) + 1;
    xcb_change_property(wm->c, XCB_PROP_MODE_REPLACE, wm->root, wm->atoms[DESKTOP_NAMES],
                        wm->atoms[UTF8], 8, (uint32_t)length, names);
}

static void switch_workspace(struct WM *wm, unsigned target, uint32_t time)
{
    target = fg_workspace_clamp(&wm->ws, target);
    if (target == FG_WORKSPACE_ALL || target == wm->ws.current) return;
    if (wm->drag.window) {
        wm->drag.window = XCB_NONE;
        xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    }
    wm->ws.current = target;
    /* Map the arriving windows first so that the desktop never shows an empty frame. */
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->kind == APPLICATION && fg_workspace_shows(&wm->ws, c->workspace) && !c->aside) set_away(wm, c, false);
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->kind == APPLICATION && !fg_workspace_shows(&wm->ws, c->workspace)) set_away(wm, c, true);
    publish_workspaces(wm);
    struct Client *next = fg_workspace_recall(&wm->ws, target);
    if (next && !next->minimized && !next->away) focus(wm, next, time);
    else {
        xcb_window_t previous = wm->focused;
        wm->focused = XCB_NONE;
        focus_remaining(wm, XCB_NONE);
        (void)previous;
    }
    restack_shell(wm);
}

static void move_to_workspace(struct WM *wm, struct Client *c, unsigned target)
{
    if (!c || c->kind != APPLICATION || c->pip) return;
    target = fg_workspace_clamp(&wm->ws, target);
    if (c->workspace == target) return;
    fg_workspace_forget(&wm->ws, c);
    c->workspace = target;
    property(wm, c->id, WIN_DESKTOP, XCB_ATOM_CARDINAL, 1, &target);
    bool away = !fg_workspace_shows(&wm->ws, target);
    slide_settle(wm, c);
    c->aside = false;
    set_away(wm, c, away);
    if (away) {
        if (target != FG_WORKSPACE_ALL) fg_workspace_remember(&wm->ws, target, c);
        focus_remaining(wm, c->id);
    }
}

static void resize_workspaces(struct WM *wm, unsigned count)
{
    unsigned current = wm->ws.current;
    void *focus_memory[FG_WORKSPACES_MAX];
    memcpy(focus_memory, wm->ws.focus, sizeof(focus_memory));
    fg_workspaces_init(&wm->ws, count);
    memcpy(wm->ws.focus, focus_memory, sizeof(focus_memory));
    for (unsigned i = wm->ws.count; i < FG_WORKSPACES_MAX; ++i) wm->ws.focus[i] = NULL;
    wm->ws.current = fg_workspace_clamp(&wm->ws, current);
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind != APPLICATION || c->workspace == FG_WORKSPACE_ALL || c->workspace < wm->ws.count) continue;
        c->workspace = wm->ws.count - 1;
        property(wm, c->id, WIN_DESKTOP, XCB_ATOM_CARDINAL, 1, &c->workspace);
    }
    unsigned target = wm->ws.current;
    wm->ws.current = current;
    if (target != current) switch_workspace(wm, target, XCB_CURRENT_TIME);
    else for (struct Client *c = wm->clients; c; c = c->next)
        if (c->kind == APPLICATION) set_away(wm, c, c->aside || !fg_workspace_shows(&wm->ws, c->workspace));
    publish_workspaces(wm);
}

static unsigned initial_workspace(struct WM *wm, xcb_window_t id, bool existing)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        id, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 0, 1), NULL);
    xcb_window_t parent = r && r->format == 32 && r->value_len ? *(xcb_window_t *)xcb_get_property_value(r) : XCB_NONE;
    free(r);
    struct Client *owner = parent ? client_for(wm, parent) : NULL;
    if (owner && owner->kind == APPLICATION) return owner->workspace;
    if (!existing) return wm->ws.current;
    /* Windows that survive a window-manager restart keep their workspace. */
    r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, id, wm->atoms[WIN_DESKTOP],
        XCB_ATOM_CARDINAL, 0, 1), NULL);
    unsigned ws = r && r->format == 32 && r->value_len ? *(uint32_t *)xcb_get_property_value(r) : wm->ws.current;
    free(r);
    return fg_workspace_clamp(&wm->ws, ws);
}

/* Who a window belongs to, for saving the session, and its saved place when the session is being restored. */
static const FgSavedWindow *identify(struct WM *wm, struct Client *c, bool existing)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id,
        XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 0, 1), NULL);
    c->transient = r && r->format == 32 && r->value_len && *(xcb_window_t *)xcb_get_property_value(r);
    free(r);
    xcb_icccm_get_wm_class_reply_t klass;
    if (xcb_icccm_get_wm_class_reply(wm->c, xcb_icccm_get_wm_class(wm->c, c->id), &klass, NULL)) {
        c->app = strdup(klass.class_name ? klass.class_name : klass.instance_name ? klass.instance_name : "");
        xcb_icccm_get_wm_class_reply_wipe(&klass);
    }
    r = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false, c->id, wm->atoms[WM_PID],
        XCB_ATOM_CARDINAL, 0, 1), NULL);
    c->pid = r && r->format == 32 && r->value_len ? (pid_t)*(uint32_t *)xcb_get_property_value(r) : 0;
    free(r);
    if (!fg_app_profile_of_pid(c->pid, c->profile, sizeof c->profile)) c->profile[0] = '\0';
    if (existing || c->transient || !wm->restore) return NULL;
    return fg_session_claim(wm->restore, c->app, c->pid);
}

static void place_zone(struct WM *wm, struct Client *c, FgZone zone, FgRect monitor);

static void restore_placement(struct WM *wm, struct Client *c, const FgSavedWindow *saved)
{
    FgRect monitor = monitor_at(wm, c->floating.x + c->floating.width / 2, c->floating.y + c->floating.height / 2);
    if (saved->placement == FG_PLACE_ZONE) place_zone(wm, c, saved->zone, monitor);
    else if (saved->placement == FG_PLACE_MAXIMIZED) place(wm, c, MAXIMIZED, monitor);
    else if (saved->placement == FG_PLACE_FULLSCREEN) place(wm, c, FULLSCREEN, monitor);
    if (saved->minimized) minimize(wm, c);
}

static gboolean snapshot(gpointer data)
{
    struct WM *wm = data;
    FgSession *session = fg_session_new();
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (c->kind != APPLICATION || c->transient) continue;
        static const FgPlacement places[] = {[FLOATING] = FG_PLACE_FLOATING, [ZONED] = FG_PLACE_ZONE,
                                             [MAXIMIZED] = FG_PLACE_MAXIMIZED, [FULLSCREEN] = FG_PLACE_FULLSCREEN};
        FgRect box = c->placement == FLOATING ? c->rect : c->floating;
        FgRect output = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
        unsigned ws = c->workspace == FG_WORKSPACE_ALL ? wm->ws.current : c->workspace;
        fg_session_add(session, c->app, c->pid, ws, output, box, places[c->placement], c->zone, c->minimized);
    }
    fg_session_save(session);
    fg_session_free(session);
    return G_SOURCE_CONTINUE;
}

static void manage(struct WM *wm, xcb_window_t id, bool existing)
{
    struct Client *known = client_for(wm, id);
    if (known && !existing && known->minimized && !known->away) activate(wm, known, XCB_CURRENT_TIME);
    if (id == wm->check || known) return;
    xcb_get_window_attributes_reply_t *attrs = xcb_get_window_attributes_reply(wm->c,
            xcb_get_window_attributes(wm->c, id), NULL);
    if (!attrs) return;
    bool skip = attrs->override_redirect || attrs->_class == XCB_WINDOW_CLASS_INPUT_ONLY ||
                (existing && attrs->map_state == XCB_MAP_STATE_UNMAPPED);
    free(attrs);
    if (skip) return;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(wm->c, xcb_get_geometry(wm->c, id), NULL);
    if (!g) return;
    struct Client *c = calloc(1, sizeof(*c));
    if (!c) { free(g); return; }
    c->id = id;
    c->opened = ++wm->manage_count;
    c->floating = c->rect = (FgRect){g->x, g->y, g->width, g->height};
    free(g);
    if (contains_atom(wm, id, WIN_TYPE, DESKTOP)) c->kind = WALLPAPER;
    else if (contains_atom(wm, id, WIN_TYPE, DOCK)) c->kind = PANEL;
    c->dock_covered = -1;
    if (c->kind == PANEL) {
        uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(wm->c, id, XCB_CW_EVENT_MASK, &events);
        read_strut(wm, c);
        read_title(wm, c);
        c->is_dock = c->title && strcmp(c->title, "Stillo Dock") == 0;
    }
    struct Client **last = &wm->clients;
    while (*last) last = &(*last)->next;
    *last = c;
    uint32_t normal[] = {XCB_ICCCM_WM_STATE_NORMAL, XCB_NONE};
    c->workspace = c->kind == APPLICATION ? initial_workspace(wm, id, existing) : FG_WORKSPACE_ALL;
    const FgSavedWindow *saved = c->kind == APPLICATION ? identify(wm, c, existing) : NULL;
    if (saved) c->workspace = fg_workspace_clamp(&wm->ws, saved->workspace);
    property(wm, id, WM_STATE, wm->atoms[WM_STATE], 2, normal);
    property(wm, id, WIN_DESKTOP, XCB_ATOM_CARDINAL, 1, &c->workspace);
    if (c->kind == APPLICATION) {
        uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(wm->c, id, XCB_CW_EVENT_MASK, &events);
        read_frame(wm, c);
        if (wm->has_shape) {
            xcb_shape_query_extents_reply_t *shape = xcb_shape_query_extents_reply(wm->c,
                xcb_shape_query_extents(wm->c, id), NULL);
            c->own_shape = shape && shape->bounding_shaped;
            free(shape);
        }
        read_title(wm, c);
        read_decorated(wm, c);
        round_corners(wm, c);
        for (int b = 1; b <= 3; ++b)
            xcb_grab_button(wm->c, false, id, XCB_EVENT_MASK_BUTTON_PRESS |
                XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
                XCB_GRAB_MODE_SYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE, b, XCB_MOD_MASK_ANY);
        if (saved) {
            FgRect box = fg_session_fit(saved, wm->monitors, wm->num_monitors, NULL);
            c->floating = box;
            set_rect(wm, c, box);
        } else if (!existing && c->rect.x == 0 && c->rect.y == 0) {
            FgRect r = c->rect, m = work_area(wm, monitor_at(wm, 0, 0));
            r.x = m.x + (m.width > r.width ? (m.width - r.width) / 2 : 0);
            int bar = c->decorated ? FG_DECOR_HEIGHT : 0;
            r.y = m.y + bar + (m.height - bar > r.height ? (m.height - bar - r.height) / 2 : 0);
            set_rect(wm, c, r);
        } else if (!existing && c->decorated) {
            /* Keep a new window's title bar below the top bar, where it can be reached. */
            FgRect m = work_area(wm, monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2));
            if (c->rect.y < m.y + FG_DECOR_HEIGHT) set_rect(wm, c, (FgRect){c->rect.x, m.y + FG_DECOR_HEIGHT,
                                                                           c->rect.width, c->rect.height});
        }
    }
    bool full = contains_atom(wm, id, NET_STATE, FULL);
    bool max = contains_atom(wm, id, NET_STATE, MAX_HORZ) && contains_atom(wm, id, NET_STATE, MAX_VERT);
    if (!existing && c->kind == APPLICATION) {
        stack(wm, id, XCB_STACK_MODE_ABOVE);
        begin_opening(wm, c);
    }
    if (fg_workspace_shows(&wm->ws, c->workspace)) xcb_map_window(wm->c, id);
    else if (existing) {
        c->away = true;
        ++c->pending_unmaps;
        xcb_unmap_window(wm->c, id);
    } else c->away = true;
    /* Opened some other way than through the window manager (the top bar), so only now. */
    if (c->title && strcmp(c->title, "Stillo Applications") == 0) bring_back(wm, -1, false, false);
    if (c->kind == APPLICATION) {
        sync_bar(wm, c);
        if (full || max) place(wm, c, full ? FULLSCREEN : MAXIMIZED, monitor_at(wm, c->rect.x, c->rect.y));
        if (saved) restore_placement(wm, c, saved);
        if (!full && !max && (fg_pip_title(c->title) || contains_atom(wm, id, NET_STATE, ABOVE))) pip_enter(wm, c, false);
        if (!saved || !saved->minimized) focus(wm, c, XCB_CURRENT_TIME);
    } else restack_shell(wm);
    publish_clients(wm);
    if (c->has_strut) update_outputs(wm);
}

static void forget(struct WM *wm, xcb_window_t id)
{
    struct Client **node = &wm->clients;
    while (*node && (*node)->id != id) node = &(*node)->next;
    if (!*node) return;
    struct Client *dead = *node;
    *node = dead->next;
    if (dead->held_offscreen)
        free(xcb_request_check(wm->c, xcb_composite_unredirect_window_checked(wm->c, dead->id,
                                                                            XCB_COMPOSITE_REDIRECT_AUTOMATIC)));
    fg_x11_switcher_forget(&wm->switcher, dead);
    bool reserved = dead->kind == PANEL && dead->has_strut;
    fg_x11_end_motion(&wm->renderer, &dead->motion);
    fg_x11_drop_snapshot(&wm->renderer, &dead->snapshot);
    if (wm->restore_focus == id) wm->restore_focus = XCB_NONE;
    fg_workspace_forget(&wm->ws, dead);
    fg_x11_decor_destroy(&dead->decor);
    fg_x11_ring_destroy(&dead->ring);
    if (wm->bar_press == dead) wm->bar_press = NULL;
    if (wm->bar_hold == dead) wm->bar_hold = NULL;
    free(dead->title);
    free(dead->app);
    free(dead);
    if (wm->drag.window == id) {
        wm->drag.window = XCB_NONE;
        xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    }
    focus_remaining(wm, id);
    publish_clients(wm);
    if (reserved) update_outputs(wm);
}

static void configure(struct WM *wm, const xcb_configure_request_event_t *e)
{
    struct Client *c = client_for(wm, e->window);
    if (c && c->placement != FLOATING) {
        xcb_configure_notify_event_t reply = {.response_type = XCB_CONFIGURE_NOTIFY, .event = c->id,
            .window = c->id, .x = c->rect.x, .y = c->rect.y, .width = c->rect.width, .height = c->rect.height};
        xcb_send_event(wm->c, false, c->id, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&reply);
        return;
    }
    if (c && c->pip && wm->drag.window != c->id && (e->value_mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT))) {
        /* A pinned window may change its size; it stays in its corner. */
        FgRect asked = c->rect;
        if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) asked.width = e->width;
        if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) asked.height = e->height;
        FgRect v = visible_rect(c, asked);
        pip_anchor(wm, c, v.width, v.height);
        return;
    }
    const uint32_t all[] = {(uint32_t)e->x, (uint32_t)e->y, e->width, e->height, e->border_width, e->sibling, e->stack_mode};
    uint32_t values[7];
    int n = 0;
    for (int bit = 0; bit < 7; ++bit)
        if (e->value_mask & (1u << bit)) values[n++] = all[bit];
    xcb_configure_window(wm->c, e->window, e->value_mask, values);
    if (!c) return;
    if (e->value_mask & XCB_CONFIG_WINDOW_X) c->rect.x = e->x;
    if (e->value_mask & XCB_CONFIG_WINDOW_Y) c->rect.y = e->y;
    if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) c->rect.width = e->width;
    if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) c->rect.height = e->height;
    if (e->value_mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) round_corners(wm, c);
    if (e->value_mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                         XCB_CONFIG_WINDOW_HEIGHT)) sync_bar(wm, c);
    if (e->value_mask & (XCB_CONFIG_WINDOW_STACK_MODE | XCB_CONFIG_WINDOW_SIBLING)) restack_shell(wm);
}

static FgZone zone_at(struct WM *wm, int x, int y, FgRect *monitor)
{
    *monitor = monitor_at(wm, x, y);
    return fg_drag_zone(*monitor, fg_shared_edges(*monitor, wm->monitors, wm->num_monitors), x, y);
}

static void place_zone(struct WM *wm, struct Client *c, FgZone zone, FgRect monitor)
{
    if (zone == FG_ZONE_NONE) return;
    if (zone == FG_ZONE_MAXIMIZE) { place(wm, c, MAXIMIZED, monitor); return; }
    c->zone = zone;
    place(wm, c, ZONED, monitor);
}

/* A shaped outline under the dragged window shows where it will land. */
static void show_preview(struct WM *wm, FgZone zone, FgRect monitor, xcb_window_t below)
{
    if (zone == wm->preview_zone) return;
    wm->preview_zone = zone;
    if (zone == FG_ZONE_NONE || !g_settings_get_boolean(wm->desktop_prefs, "snap-preview")) {
        if (wm->preview) xcb_unmap_window(wm->c, wm->preview);
        return;
    }
    FgRect r = fg_zone_rect(work_area(wm, monitor), zone);
    if (!wm->preview) {
        wm->preview = xcb_generate_id(wm->c);
        uint32_t accent = wm->accent ? wm->accent : 0x0a84ff;
        uint32_t values[] = {accent, accent, true};
        xcb_create_window(wm->c, XCB_COPY_FROM_PARENT, wm->preview, wm->root, 0, 0, 1, 1, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                          XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT, values);
        uint32_t opacity = UINT32_MAX / 10 * 7;
        property(wm, wm->preview, OPACITY, XCB_ATOM_CARDINAL, 1, &opacity);
        if (wm->has_shape)
            xcb_shape_rectangles(wm->c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED,
                                 wm->preview, 0, 0, 0, NULL);
    }
    set_rect(wm, &(struct Client){.id = wm->preview}, (FgRect){r.x + 6, r.y + 6, r.width - 12, r.height - 12});
    if (wm->has_shape) {
        int w = r.width - 12, h = r.height - 12, t = 5;
        xcb_rectangle_t frame[] = {{0, 0, (uint16_t)w, (uint16_t)t}, {0, (int16_t)(h - t), (uint16_t)w, (uint16_t)t},
                                   {0, 0, (uint16_t)t, (uint16_t)h}, {(int16_t)(w - t), 0, (uint16_t)t, (uint16_t)h}};
        xcb_shape_rectangles(wm->c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, XCB_CLIP_ORDERING_UNSORTED,
                             wm->preview, 0, 0, 4, frame);
    }
    uint32_t order[] = {below, XCB_STACK_MODE_BELOW};
    xcb_configure_window(wm->c, wm->preview, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, order);
    xcb_map_window(wm->c, wm->preview);
}

static void end_drag(struct WM *wm, bool snap, int x, int y)
{
    struct Client *c = client_for(wm, wm->drag.window);
    if (c && c->pip) pip_settle(wm, c);
    else if (c && snap && wm->drag.direction == DRAG_MOVE) {
        FgRect m;
        FgZone zone = zone_at(wm, x, y, &m);
        place_zone(wm, c, zone, m);
    }
    show_preview(wm, FG_ZONE_NONE, wm->screen, XCB_NONE);
    wm->drag.window = XCB_NONE;
    xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
}

static void begin_drag(struct WM *wm, struct Client *c, int direction, int x, int y, uint32_t time)
{
    if (direction < 0 || direction > DRAG_MOVE || c->kind != APPLICATION || c->away) return;
    slide_settle(wm, c);
    xcb_grab_pointer_reply_t *r = xcb_grab_pointer_reply(wm->c,
        xcb_grab_pointer(wm->c, false, wm->root, XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE,
                         XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE, time), NULL);
    bool ok = r && r->status == XCB_GRAB_STATUS_SUCCESS;
    free(r);
    if (!ok) return;
    if (c->placement != FLOATING) {
        int offset = (int)((int64_t)(x - c->rect.x) * c->floating.width / c->rect.width);
        c->floating.x = x - offset;
        int top = c->decorated ? c->rect.y - FG_DECOR_HEIGHT : c->rect.y;
        c->floating.y = y - clamp(y - top, 0, 30) + (c->decorated ? FG_DECOR_HEIGHT : 0);
        place(wm, c, FLOATING, monitor_at(wm, x, y));
    }
    wm->drag = (struct Drag){c->id, direction, x, y, c->rect};
}

static void motion(struct WM *wm, const xcb_motion_notify_event_t *e)
{
    struct Client *c = client_for(wm, wm->drag.window);
    if (!c) return;
    const struct Drag *d = &wm->drag;
    int dx = e->root_x - d->start_x, dy = e->root_y - d->start_y;
    FgRect r = d->start;
    if (d->direction == DRAG_MOVE) {
        r.x += dx; r.y += dy;
        FgRect m;
        FgZone zone = c->pip ? FG_ZONE_NONE : zone_at(wm, e->root_x, e->root_y, &m);
        if (!c->pip) show_preview(wm, zone, m, c->id);
    } else {
        /* EWMH numbers resize edges clockwise, beginning at the top-left. */
        bool left = d->direction == 0 || d->direction >= 6;
        bool top = d->direction <= 2;
        if (left) { dx = clamp(dx, INT16_MIN, r.width - 1); r.x += dx; r.width -= dx; }
        if (top) { dy = clamp(dy, INT16_MIN, r.height - 1); r.y += dy; r.height -= dy; }
        if (d->direction >= 2 && d->direction <= 4) r.width += dx;
        if (d->direction >= 4 && d->direction <= 6) r.height += dy;
    }
    set_rect(wm, c, r);
}

static void button(struct WM *wm, const xcb_button_press_event_t *e)
{
    struct Client *c = client_for(wm, e->event);
    if (c) focus(wm, c, e->time);
    if (c && (e->state & XCB_MOD_MASK_4) && (e->detail == 1 || e->detail == 3)) {
        wm->super_tap = false;
        xcb_allow_events(wm->c, XCB_ALLOW_ASYNC_POINTER, e->time);
        begin_drag(wm, c, e->detail == 1 ? DRAG_MOVE : 4, e->root_x, e->root_y, e->time);
    } else {
        xcb_allow_events(wm->c, XCB_ALLOW_REPLAY_POINTER, e->time);
    }
}

/* Title bar clicks: the buttons act on release over the same button; the rest of the bar moves the window,
 * and a double click maximizes or restores it. */
static void toggle_maximized(struct WM *wm, struct Client *c)
{
    FgRect m = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
    place(wm, c, c->placement == FLOATING ? MAXIMIZED : FLOATING, m);
}

/* The window menu: our title bars' right click, and GTK's own (_GTK_SHOW_WINDOW_MENU). */
static gboolean menu_ready(gint fd, GIOCondition condition, gpointer data)
{
    (void)condition;
    struct WM *wm = data;
    wm->menu_source = 0;
    FgMenuAction action = fg_window_menu_read(fd);
    struct Client *c = client_for(wm, wm->menu_window);
    wm->menu_window = XCB_NONE;
    if (c && c->kind == APPLICATION && !c->away) {
        switch (action) {
        case FG_MENU_PIP: if (c->pip) pip_leave(wm, c); else pip_enter(wm, c, true); break;
        case FG_MENU_MINIMIZE: minimize(wm, c); break;
        case FG_MENU_MAXIMIZE: toggle_maximized(wm, c); break;
        case FG_MENU_CLOSE: close_window(wm, c, XCB_CURRENT_TIME); break;
        case FG_MENU_NONE: break;
        }
    }
    xcb_flush(wm->c);
    return G_SOURCE_REMOVE;
}

static void open_menu(struct WM *wm, struct Client *c, int x, int y)
{
    if (wm->menu_source) g_source_remove(wm->menu_source);
    wm->menu_source = 0;
    /* The menu grabs the pointer; give up a grab of our own first. */
    xcb_ungrab_pointer(wm->c, XCB_CURRENT_TIME);
    xcb_flush(wm->c);
    unsigned flags = (c->pip ? FG_MENU_IS_PIP : 0) | (c->placement == MAXIMIZED ? FG_MENU_IS_MAXIMIZED : 0);
    int fd = fg_window_menu_open(x, y, flags);
    wm->menu_window = fd >= 0 ? c->id : XCB_NONE;
    if (fd >= 0) wm->menu_source = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, menu_ready, wm);
}

static void bar_press(struct WM *wm, struct Client *c, const xcb_button_press_event_t *e)
{
    focus(wm, c, e->time);
    if (e->detail == 3 && !fg_x11_decor_button_at(&c->decor, e->event_x, e->event_y)) {
        open_menu(wm, c, e->root_x, e->root_y);
        return;
    }
    if (e->detail != 1) return;
    FgDecorButton which = fg_x11_decor_button_at(&c->decor, e->event_x, e->event_y);
    if (which) {
        c->decor.pressed = which;
        wm->bar_press = c;
        draw_bar(wm, c);
        return;
    }
    bool twice = wm->last_click == c->decor.bar && e->time - wm->last_click_time < 400;
    wm->last_click = twice ? XCB_NONE : c->decor.bar;
    wm->last_click_time = e->time;
    if (twice) { toggle_maximized(wm, c); return; }
    /* A snapped or maximized window stays put on a plain click; it lifts out once dragged. */
    wm->bar_hold = c;
    wm->hold_x = e->root_x;
    wm->hold_y = e->root_y;
    wm->hold_time = e->time;
}

static bool bar_travel(struct WM *wm, const xcb_motion_notify_event_t *e)
{
    struct Client *c = wm->bar_hold;
    if (!c) return false;
    if (abs(e->root_x - wm->hold_x) + abs(e->root_y - wm->hold_y) < 5) return true;
    wm->bar_hold = NULL;
    begin_drag(wm, c, DRAG_MOVE, wm->hold_x, wm->hold_y, e->time);
    motion(wm, e);
    return true;
}

static void bar_release(struct WM *wm, const xcb_button_release_event_t *e)
{
    struct Client *c = wm->bar_press;
    wm->bar_press = NULL;
    FgDecorButton which = c->decor.pressed;
    c->decor.pressed = FG_DECOR_NONE;
    bool over = e->event == c->decor.bar && fg_x11_decor_button_at(&c->decor, e->event_x, e->event_y) == which;
    draw_bar(wm, c);
    if (!over) return;
    if (which == FG_DECOR_MINIMIZE) minimize(wm, c);
    else if (which == FG_DECOR_MAXIMIZE) toggle_maximized(wm, c);
    else if (which == FG_DECOR_CLOSE) close_window(wm, c, e->time);
}

static void bar_hover(struct WM *wm, struct Client *c, FgDecorButton which)
{
    if (c->decor.hover == which) return;
    c->decor.hover = which;
    draw_bar(wm, c);
}

static void appearance_changed(GSettings *settings, const char *key, gpointer data)
{
    struct WM *wm = data;
    if (key && strcmp(key, "color-scheme") != 0 && strcmp(key, "gtk-theme") != 0 &&
        strcmp(key, "font-name") != 0) return;
    g_autofree char *scheme = g_settings_get_string(settings, "color-scheme");
    g_autofree char *font = g_settings_get_string(settings, "font-name");
    bool dark = strcmp(scheme, "prefer-light") != 0;
    const FgPalette *palette = fg_palette_current(settings);
    fg_x11_decor_style(dark, palette, font);
    wm->accent = fg_palette_rgb(palette, dark, FG_TONE_ACCENT);
    if (wm->preview) xcb_change_window_attributes(wm->c, wm->preview, XCB_CW_BACK_PIXEL, &wm->accent);
    for (struct Client *c = wm->clients; c; c = c->next) draw_bar(wm, c);
    xcb_flush(wm->c);
}

/* A drag that starts on the top bar and leaves it downwards picks up the window under the pointer whose top
 * reaches the bar (maximized, snapped to full height, or placed there by the app), as its own title bar would. The shell lets go of the pointer and sends
 * _STILLO_BAR_DRAG {root x, root y, time} to the root window; the topmost such window at x on this monitor moves. */
static void drag_from_bar(struct WM *wm, int x, int y, uint32_t time)
{
    FgRect area = work_area(wm, monitor_at(wm, x, y));
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm->c, xcb_query_tree(wm->c, wm->root), NULL);
    if (!tree) return;
    xcb_window_t *order = xcb_query_tree_children(tree);
    struct Client *found = NULL;
    for (int i = xcb_query_tree_children_length(tree) - 1; i >= 0 && !found; --i) {
        struct Client *c = client_for(wm, order[i]);
        if (!c || c->kind != APPLICATION || c->minimized || c->away || c->pip) continue;
        if (c->placement == FULLSCREEN) continue;
        /* Snapped and maximized windows fill target; a floating one shows its title bar above rect, or its own
         * frame inside rect's invisible shadow margins. */
        FgRect r = c->target;
        if (c->placement == FLOATING) {
            r = c->rect;
            if (c->decorated) { r.y -= FG_DECOR_HEIGHT; r.height += FG_DECOR_HEIGHT; }
            r.x += (int)c->frame[0]; r.width -= (int)(c->frame[0] + c->frame[1]);
            r.y += (int)c->frame[2]; r.height -= (int)(c->frame[2] + c->frame[3]);
        }
        if (x >= r.x && x < r.x + r.width && r.y <= area.y + 2 && r.y + r.height > area.y + 2 &&
            r.x >= area.x - 2 && r.x < area.x + area.width)
            found = c;
    }
    free(tree);
    if (!found) return;
    focus(wm, found, time);
    begin_drag(wm, found, DRAG_MOVE, x, y, XCB_CURRENT_TIME); /* the shell has just let go of the pointer */
    xcb_flush(wm->c);
}

/* The overview sends _STILLO_MOVE_TO_MONITOR {root x, root y} to a window dropped on another monitor: it keeps
 * its zone, maximized or fullscreen state there, or its place relative to the work area. */
static void move_to_monitor(struct WM *wm, struct Client *c, int x, int y)
{
    FgRect from = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
    FgRect to = monitor_at(wm, x, y);
    if (c->pip || (from.x == to.x && from.y == to.y && from.width == to.width && from.height == to.height)) return;
    FgRect a = work_area(wm, from), b = work_area(wm, to);
    if (c->placement == FLOATING) {
        set_rect(wm, c, fg_rect_carry(c->rect, a, b));
        return;
    }
    c->floating = fg_rect_carry(c->floating, a, b);
    place(wm, c, c->placement, to);
}

static void client_message(struct WM *wm, const xcb_client_message_event_t *e)
{
    if (e->window == wm->root && e->type == wm->atoms[BAR_DRAG] && e->format == 32) {
        drag_from_bar(wm, (int32_t)e->data.data32[0], (int32_t)e->data.data32[1], e->data.data32[2]);
        return;
    }
    if (e->window == wm->root && e->type == wm->atoms[CURRENT_DESKTOP] && e->format == 32) {
        switch_workspace(wm, e->data.data32[0], e->data.data32[1]);
        return;
    }
    struct Client *c = client_for(wm, e->window);
    if (!c || c->kind != APPLICATION || e->format != 32) return;
    const uint32_t *v = e->data.data32;
    if (e->type == wm->atoms[ACTIVE]) {
        activate(wm, c, v[1]);
    } else if (e->type == wm->atoms[CHANGE_STATE] && v[0] == XCB_ICCCM_WM_STATE_ICONIC) {
        minimize(wm, c);
    } else if (e->type == wm->atoms[WIN_DESKTOP]) {
        move_to_workspace(wm, c, v[0]);
    } else if (e->type == wm->atoms[MOVE_TO_MONITOR]) {
        move_to_monitor(wm, c, (int32_t)v[0], (int32_t)v[1]);
    } else if (e->type == wm->atoms[CLOSE]) {
        close_window(wm, c, v[0]);
    } else if (e->type == wm->atoms[MOVERESIZE]) {
        if (v[2] == DRAG_CANCEL && wm->drag.window == c->id) end_drag(wm, false, 0, 0);
        else if (v[2] <= DRAG_MOVE) begin_drag(wm, c, (int)v[2], (int32_t)v[0], (int32_t)v[1], XCB_CURRENT_TIME);
    } else if (e->type == wm->atoms[SHOW_MENU]) {
        open_menu(wm, c, (int32_t)v[1], (int32_t)v[2]);
    } else if (e->type == wm->atoms[NET_STATE] && v[0] <= 2 && (v[1] == wm->atoms[ABOVE] || v[2] == wm->atoms[ABOVE])) {
        /* Browsers keep their picture-in-picture players above other windows. */
        bool enable = v[0] == 1 || (v[0] == 2 && !c->pip);
        if (enable) pip_enter(wm, c, false);
        else pip_leave(wm, c);
    } else if (e->type == wm->atoms[NET_STATE] && v[0] <= 2) {
        enum Placement target;
        if (v[1] == wm->atoms[FULL] || v[2] == wm->atoms[FULL]) target = FULLSCREEN;
        else if (v[1] == wm->atoms[MAX_VERT] || v[1] == wm->atoms[MAX_HORZ] ||
                 v[2] == wm->atoms[MAX_VERT] || v[2] == wm->atoms[MAX_HORZ]) target = MAXIMIZED;
        else return;
        bool enable = v[0] == 1 || (v[0] == 2 && c->placement != target);
        if (!enable && c->placement != target) return;
        FgRect m = monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2);
        place(wm, c, enable ? target : (target == FULLSCREEN ? c->before_fullscreen : FLOATING), m);
    }
}

static void grab_keys(struct WM *wm)
{
    xcb_ungrab_key(wm->c, XCB_GRAB_ANY, wm->root, XCB_MOD_MASK_ANY);
    static const uint16_t locks[] = {0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2};
    FgAccel taps[] = {{XK_Super_L, 0}, {XK_Super_R, 0}};
    for (int a = -1; a <= FG_ACT_COUNT; ++a) {
        unsigned n = a < 0 ? 2 : a == FG_ACT_COUNT ? wm->bindings.plugin_count : wm->bindings.count[a];
        for (unsigned i = 0; i < n; ++i) {
            FgAccel accel = a < 0 ? taps[i] : a == FG_ACT_COUNT ? wm->bindings.plugin_accel[i] : wm->bindings.accel[a][i];
            xcb_keycode_t *codes = xcb_key_symbols_get_keycode(wm->keys, accel.sym);
            /* The switcher's shortcuts with Shift open it going backwards. */
            bool backwards = (a == FG_ACT_SWITCH_WINDOWS || a == FG_ACT_SWITCH_GROUP) && !(accel.mods & FG_MOD_SHIFT);
            for (xcb_keycode_t *k = codes; k && *k; ++k)
                for (size_t j = 0; j < sizeof(locks)/sizeof(locks[0]); ++j)
                    for (int shift = 0; shift <= (backwards ? 1 : 0); ++shift)
                        xcb_grab_key(wm->c, false, wm->root,
                                     (uint16_t)(accel.mods | locks[j] | (shift ? XCB_MOD_MASK_SHIFT : 0)), *k,
                                     XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC);
            free(codes);
        }
    }
}

static void bindings_changed(GSettings *settings, const char *key, gpointer data)
{
    (void)settings;
    (void)key;
    struct WM *wm = data;
    fg_bindings_load(&wm->bindings);
    grab_keys(wm);
    xcb_flush(wm->c);
}

/* app-profiles.ini changed: profile border colours may have come, gone or changed. */
static void profile_styles_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event,
                                   gpointer data)
{
    (void)monitor; (void)file; (void)other;
    if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_CREATED &&
        event != G_FILE_MONITOR_EVENT_DELETED && event != G_FILE_MONITOR_EVENT_MOVED_IN &&
        event != G_FILE_MONITOR_EVENT_RENAMED) return;
    struct WM *wm = data;
    fg_profile_styles_reload();
    for (struct Client *c = wm->clients; c; c = c->next) sync_ring(wm, c);
    restack_bars(wm);
    xcb_flush(wm->c);
}

static void desktop_changed(GSettings *settings, const char *key, gpointer data)
{
    struct WM *wm = data;
    if (g_strcmp0(key, "workspace-count") == 0) {
        resize_workspaces(wm, (unsigned)g_settings_get_int(settings, key));
        xcb_flush(wm->c);
    }
    if (key && g_str_has_prefix(key, "hot-corner-")) arrange_corners(wm);
}

/* ---- The window switcher (switcher.c) ---- */

static void switcher_choose(void *data, void *window, uint32_t time)
{
    struct WM *wm = data;
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c == window) { activate(wm, c, time); return; }
}

static cairo_surface_t *switcher_preview(void *data, void *window, FgX11Snapshot *own, int *width, int *height)
{
    struct WM *wm = data;
    struct Client *c = window;
    if (c->minimized || c->away) {
        /* Not on screen: the last look of a minimized or moved aside window, or nothing (the icon shows). */
        if (!(c->minimized || c->aside) || !c->snapshot.image) return NULL;
        *width = c->snapshot.width;
        *height = c->snapshot.height;
        return c->snapshot.image;
    }
    fg_x11_take_snapshot(&wm->renderer, own, c->id, c->rect);
    *width = own->width;
    *height = own->height;
    return own->image;
}

static int monitor_index(const struct WM *wm, FgRect r)
{
    int cx = r.x + r.width / 2, cy = r.y + r.height / 2;
    FgRect m = monitor_at(wm, cx, cy);
    for (int i = 0; i < wm->num_monitors; ++i)
        if (wm->monitors[i].x == m.x && wm->monitors[i].y == m.y && wm->monitors[i].width == m.width &&
            wm->monitors[i].height == m.height) return i;
    return -1;
}

static int client_monitor(const struct WM *wm, const struct Client *c)
{
    return monitor_index(wm, c->rect);
}

static int compare_use(const void *a, const void *b)
{
    const struct Client *x = *(struct Client *const *)a, *y = *(struct Client *const *)b;
    return x->used > y->used ? -1 : x->used < y->used;
}

static bool compositor_running(struct WM *wm)
{
    if (!wm->compositor_selection) return false;
    xcb_get_selection_owner_reply_t *owner = xcb_get_selection_owner_reply(wm->c,
        xcb_get_selection_owner(wm->c, wm->compositor_selection), NULL);
    bool running = owner && owner->owner;
    free(owner);
    return running;
}

/* Without a compositor a covered window has no picture of itself to preview. While the switcher is up the
 * listed windows are drawn offscreen (the server still shows them as before), so their previews are whole. */
static void hold_offscreen(struct WM *wm, const FgSwitchList *list)
{
    if (!wm->renderer.composite || list->prefs.style != FG_SWITCH_STYLE_PREVIEWS) return;
    for (size_t i = 0; i < list->window_count; ++i) {
        struct Client *c = list->windows[i].handle;
        if (c->held_offscreen || c->minimized || c->away) continue;
        xcb_generic_error_t *e = xcb_request_check(wm->c, xcb_composite_redirect_window_checked(wm->c, c->id,
                                                                    XCB_COMPOSITE_REDIRECT_AUTOMATIC));
        c->held_offscreen = !e;
        free(e);
    }
}

static void switcher_closed(void *data)
{
    struct WM *wm = data;
    for (struct Client *c = wm->clients; c; c = c->next) {
        if (!c->held_offscreen) continue;
        xcb_composite_unredirect_window(wm->c, c->id, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
        c->held_offscreen = false;
    }
}

static void open_switcher(struct WM *wm, bool single_app, bool backwards, uint16_t mods, uint32_t time)
{
    if (wm->switcher) return;
    size_t count = 0;
    for (struct Client *c = wm->clients; c; c = c->next) ++count;
    struct Client **order = calloc(count ? count : 1, sizeof(*order));
    FgSwitchWindow *windows = calloc(count ? count : 1, sizeof(*windows));
    size_t n = 0;
    for (struct Client *c = wm->clients; c && order && windows; c = c->next) {
        if (c->kind != APPLICATION || c->transient || contains_atom(wm, c->id, NET_STATE, SKIP_TASKBAR)) continue;
        order[n++] = c;
    }
    if (n > 1) qsort(order, n, sizeof(*order), compare_use);
    for (size_t i = 0; i < n; ++i) {
        struct Client *c = order[i];
        windows[i] = (FgSwitchWindow){.handle = c, .app_id = c->app, .profile = c->profile[0] ? c->profile : NULL,
                                      .title = c->title, .workspace = c->pip ? FG_WORKSPACE_ALL : c->workspace,
                                      .monitor = monitor_index(wm, c->rect), .minimized = c->minimized,
                                      .focused = c->id == wm->focused, .opened = c->opened,
                                      .rect = visible_rect(c, c->rect)};
    }
    /* It opens on the display under the pointer. */
    FgRect monitor = wm->screen;
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(wm->c, xcb_query_pointer(wm->c, wm->root), NULL);
    if (p) monitor = monitor_at(wm, p->root_x, p->root_y);
    free(p);
    FgSwitchPrefs prefs;
    fg_switch_prefs_load(&prefs);
    FgSwitchList list;
    bool listed = windows && fg_switch_build(&list, &prefs, windows, n, wm->ws.current, monitor_index(wm, monitor),
                                             single_app);
    free(windows);
    free(order);
    if (!listed) {
        fg_switch_free(&list);
        return;
    }
    fg_switch_select_initial(&list, backwards);
    bool composited = compositor_running(wm);
    if (!composited && mods) hold_offscreen(wm, &list);
    FgX11SwitcherHost host = {wm->c, wm->root, &wm->renderer, wm, switcher_choose, switcher_preview, switcher_closed,
                              composited};
    wm->switcher = fg_x11_switcher_open(&host, &list, work_area(wm, monitor), mods, time);
}

static void run_action(struct WM *wm, int action, uint32_t time)
{
    struct Client *c = client_for(wm, wm->focused);
    if (c && c->away) c = NULL;
    FgRect m = c ? monitor_at(wm, c->rect.x + c->rect.width / 2, c->rect.y + c->rect.height / 2) : wm->screen;
    static const FgZone tiles[] = {FG_ZONE_TOP_LEFT, FG_ZONE_TOP_RIGHT, FG_ZONE_BOTTOM_LEFT, FG_ZONE_BOTTOM_RIGHT,
                                   FG_ZONE_LEFT_THIRD, FG_ZONE_CENTER_THIRD, FG_ZONE_RIGHT_THIRD,
                                   FG_ZONE_LEFT_TWO_THIRDS, FG_ZONE_RIGHT_TWO_THIRDS};
    switch (action) {
    case FG_ACT_OVERVIEW: toggle_overview(wm); return;
    case FG_ACT_SHOW_DESKTOP: case FG_ACT_SHOW_DESKTOP_DISPLAY:
        toggle_aside(wm, action == FG_ACT_SHOW_DESKTOP_DISPLAY);
        return;
    case FG_ACT_TERMINAL: fg_launch_terminal(); return;
    case FG_ACT_AGENT_TRANSLATE: fg_agent_translate(); return;
    case FG_ACT_LOCK: advance_motions(wm, true); fg_lock_session(); return;
    case FG_ACT_SCREENSHOT_UI: fg_launch_screenshot("--ui"); return;
    case FG_ACT_SCREENSHOT_SCREEN: fg_launch_screenshot("--screen"); return;
    case FG_ACT_SCREENSHOT_WINDOW: fg_launch_screenshot("--window"); return;
    case FG_ACT_SCREENSHOT_AREA: fg_launch_screenshot("--area"); return;
    case FG_ACT_SCREEN_RECORD: fg_launch_screenshot("--record"); return;
    case FG_ACT_SWITCH_WINDOWS: case FG_ACT_SWITCH_GROUP: open_switcher(wm, action == FG_ACT_SWITCH_GROUP, false, 0, time); return;
    case FG_ACT_WORKSPACE_PREV: case FG_ACT_WORKSPACE_NEXT:
        switch_workspace(wm, fg_workspace_step(&wm->ws, wm->ws.current, action == FG_ACT_WORKSPACE_NEXT ? 1 : -1), time);
        return;
    default: break;
    }
    if (action >= FG_ACT_WORKSPACE_1 && action < FG_ACT_MOVE_1) {
        switch_workspace(wm, (unsigned)(action - FG_ACT_WORKSPACE_1), time);
        return;
    }
    if (!c) return;
    if (action >= FG_ACT_MOVE_1) {
        if ((unsigned)(action - FG_ACT_MOVE_1) < wm->ws.count) move_to_workspace(wm, c, (unsigned)(action - FG_ACT_MOVE_1));
        return;
    }
    switch (action) {
    case FG_ACT_MOVE_PREV: case FG_ACT_MOVE_NEXT:
        move_to_workspace(wm, c, fg_workspace_step(&wm->ws, c->workspace, action == FG_ACT_MOVE_NEXT ? 1 : -1));
        break;
    case FG_ACT_CLOSE: close_window(wm, c, time); break;
    case FG_ACT_MINIMIZE: minimize(wm, c); break;
    case FG_ACT_SNAP_LEFT: place_zone(wm, c, FG_ZONE_LEFT, m); break;
    case FG_ACT_SNAP_RIGHT: place_zone(wm, c, FG_ZONE_RIGHT, m); break;
    case FG_ACT_MAXIMIZE: place(wm, c, MAXIMIZED, m); break;
    case FG_ACT_RESTORE: if (c->pip) pip_leave(wm, c); else place(wm, c, FLOATING, m); break;
    case FG_ACT_PIP: if (c->pip) pip_leave(wm, c); else pip_enter(wm, c, true); break;
    case FG_ACT_TILE_TOP_LEFT: case FG_ACT_TILE_TOP_RIGHT: case FG_ACT_TILE_BOTTOM_LEFT: case FG_ACT_TILE_BOTTOM_RIGHT:
    case FG_ACT_TILE_LEFT_THIRD: case FG_ACT_TILE_CENTER_THIRD: case FG_ACT_TILE_RIGHT_THIRD:
    case FG_ACT_TILE_LEFT_TWO_THIRDS: case FG_ACT_TILE_RIGHT_TWO_THIRDS:
        place_zone(wm, c, tiles[action - FG_ACT_TILE_TOP_LEFT], m);
        break;
    }
}

static void key(struct WM *wm, const xcb_key_press_event_t *e, bool pressed)
{
    xcb_keysym_t sym = xcb_key_symbols_get_keysym(wm->keys, e->detail, 0);
    uint16_t mod = e->state & ~(XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2);
    /* Shift with the switcher's shortcut goes backwards. */
    int action = fg_bindings_lookup(&wm->bindings, sym, mod);
    bool backwards = false;
    if (action < 0 && (mod & XCB_MOD_MASK_SHIFT)) {
        int plain = fg_bindings_lookup(&wm->bindings, sym, mod & ~XCB_MOD_MASK_SHIFT);
        if (plain == FG_ACT_SWITCH_WINDOWS || plain == FG_ACT_SWITCH_GROUP) action = plain, backwards = true;
    }
    if (wm->switcher) {
        bool closed;
        if (pressed && action == FG_ACT_LOCK) {
            fg_x11_switcher_close(wm->switcher, false, e->time);
            wm->switcher = NULL;
            run_action(wm, action, e->time);
            return;
        }
        fg_x11_switcher_event(wm->switcher, (const xcb_generic_event_t *)e,
                              pressed ? sym : xcb_key_symbols_get_keysym(wm->keys, e->detail, 0), action, &closed);
        if (closed) wm->switcher = NULL;
        wm->super_tap = false;
        return;
    }
    if (sym == XK_Super_L || sym == XK_Super_R) {
        if (pressed) wm->super_tap = mod == 0;
        else {
            if (wm->super_tap) toggle_overview(wm);
            wm->super_tap = false;
        }
        return;
    }
    if (!pressed) return;
    wm->super_tap = false;
    if (action == FG_ACT_SWITCH_WINDOWS || action == FG_ACT_SWITCH_GROUP) {
        open_switcher(wm, action == FG_ACT_SWITCH_GROUP, backwards, mod, e->time);
        return;
    }
    if (action >= FG_ACT_COUNT) fg_run_plugin_shortcut(&wm->bindings, action);
    else if (action >= 0) run_action(wm, action, e->time);
}

static bool initialize(struct WM *wm)
{
    int screen_no = 0;
    wm->c = xcb_connect(NULL, &screen_no);
    if (xcb_connection_has_error(wm->c)) { fprintf(stderr, "Stillo: cannot open X display\n"); return false; }
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(wm->c));
    for (int i = 0; i < screen_no; ++i) xcb_screen_next(&screens);
    xcb_screen_t *screen = screens.data;
    wm->root = screen->root;
    fg_x11_renderer_init(&wm->renderer, wm->c, screen);
    wm->screen = (FgRect){0, 0, screen->width_in_pixels, screen->height_in_pixels};
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                    XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_generic_error_t *err = xcb_request_check(wm->c,
        xcb_change_window_attributes_checked(wm->c, wm->root, XCB_CW_EVENT_MASK, &mask));
    if (err) {
        fprintf(stderr, "Stillo: cannot acquire Xorg window management (X11 error %u)\n", err->error_code);
        free(err);
        return false;
    }
    xcb_intern_atom_cookie_t cookies[ATOM_COUNT];
    for (int i = 0; i < ATOM_COUNT; ++i)
        cookies[i] = xcb_intern_atom(wm->c, false, (uint16_t)strlen(atom_names[i]), atom_names[i]);
    for (int i = 0; i < ATOM_COUNT; ++i) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(wm->c, cookies[i], NULL);
        if (!r) return false;
        wm->atoms[i] = r->atom;
        free(r);
    }
    wm->check = xcb_generate_id(wm->c);
    xcb_create_window(wm->c, XCB_COPY_FROM_PARENT, wm->check, wm->root, -1, -1, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, NULL);
    property(wm, wm->root, WM_CHECK, XCB_ATOM_WINDOW, 1, &wm->check);
    property(wm, wm->check, WM_CHECK, XCB_ATOM_WINDOW, 1, &wm->check);
    xcb_change_property(wm->c, XCB_PROP_MODE_REPLACE, wm->check, wm->atoms[WM_NAME],
                        wm->atoms[UTF8], 8, 6, "Stillo");
    property(wm, wm->root, SUPPORTED, XCB_ATOM_ATOM, ATOM_COUNT - SUPPORTED, &wm->atoms[SUPPORTED]);
    uint32_t zero[] = {0, 0};
    wm->desktop_prefs = g_settings_new("org.stillo.desktop");
    fg_workspaces_init(&wm->ws, fg_workspace_count_setting());
    xcb_get_property_reply_t *previous = xcb_get_property_reply(wm->c, xcb_get_property(wm->c, false,
        wm->root, wm->atoms[CURRENT_DESKTOP], XCB_ATOM_CARDINAL, 0, 1), NULL);
    if (previous && previous->format == 32 && previous->value_len)
        wm->ws.current = fg_workspace_clamp(&wm->ws, *(uint32_t *)xcb_get_property_value(previous));
    free(previous);
    publish_workspaces(wm);
    property(wm, wm->root, VIEWPORT, XCB_ATOM_CARDINAL, 2, zero);
    const xcb_query_extension_reply_t *shape = xcb_get_extension_data(wm->c, &xcb_shape_id);
    wm->has_shape = shape && shape->present;
    fg_x11_decor_setup(wm->c, screen, wm->has_shape);
    GSettingsSchemaSource *sources = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) look = sources ? g_settings_schema_source_lookup(sources,
        "org.gnome.desktop.interface", TRUE) : NULL;
    if (look && g_settings_schema_has_key(look, "color-scheme")) {
        wm->interface_prefs = g_settings_new_full(look, NULL, NULL);
        g_signal_connect(wm->interface_prefs, "changed", G_CALLBACK(appearance_changed), wm);
        appearance_changed(wm->interface_prefs, NULL, wm);
    }
    {
        g_autofree char *dir = fg_profile_styles_dir();
        g_autofree char *path = g_build_filename(dir, fg_profile_styles_file(), NULL);
        g_autoptr(GFile) styles = g_file_new_for_path(path);
        GFileMonitor *monitor = g_file_monitor_file(styles, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
        if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(profile_styles_changed), wm); /* lives with the WM */
    }
    property(wm, wm->root, ACTIVE, XCB_ATOM_WINDOW, 1, zero);
    property(wm, wm->root, CLIENT_LIST, XCB_ATOM_WINDOW, 0, NULL);
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(wm->c, &xcb_randr_id);
    if (ext && ext->present) {
        xcb_randr_query_version_reply_t *r = xcb_randr_query_version_reply(wm->c,
                xcb_randr_query_version(wm->c, 1, 5), NULL);
        if (r && (r->major_version > 1 || (r->major_version == 1 && r->minor_version >= 5))) {
            wm->randr_event = ext->first_event;
            xcb_randr_select_input(wm->c, wm->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
                                  XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
        }
        free(r);
    }
    update_outputs(wm);
    wm->keys = xcb_key_symbols_alloc(wm->c);
    if (!wm->keys) return false;
    fg_bindings_load(&wm->bindings);
    grab_keys(wm);
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) keys = schemas ? g_settings_schema_source_lookup(schemas,
        "org.stillo.desktop.keybindings", TRUE) : NULL;
    if (keys) {
        wm->key_prefs = g_settings_new_full(keys, NULL, NULL);
        g_signal_connect(wm->key_prefs, "changed", G_CALLBACK(bindings_changed), wm);
    }
    g_signal_connect(wm->desktop_prefs, "changed", G_CALLBACK(desktop_changed), wm);
    fg_x11_xkb_options_watch();
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm->c, xcb_query_tree(wm->c, wm->root), NULL);
    if (tree) {
        xcb_window_t *ids = xcb_query_tree_children(tree);
        int n = xcb_query_tree_children_length(tree);
        for (int i = 0; i < n; ++i) manage(wm, ids[i], true);
        free(tree);
    }
    xcb_flush(wm->c);
    start_compositor(wm, screen_no);
    return true;
}

/* Raw key events reach the window manager whichever window has focus, without taking keys from apps. */
static void watch_raw_keys(struct WM *wm)
{
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(wm->c, &xcb_input_id);
    if (!ext || !ext->present) return;
    wm->xinput_opcode = ext->major_opcode;
    struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } raw = {{XCB_INPUT_DEVICE_ALL_MASTER, 1}, XCB_INPUT_XI_EVENT_MASK_RAW_KEY_PRESS | XCB_INPUT_XI_EVENT_MASK_RAW_KEY_RELEASE};
    xcb_input_xi_select_events(wm->c, wm->root, 1, &raw.head);
}

static bool raw_key(struct WM *wm, const xcb_generic_event_t *event)
{
    if (!wm->xinput_opcode || (event->response_type & 0x7f) != XCB_GE_GENERIC) return false;
    const xcb_ge_generic_event_t *ge = (const void *)event;
    if (ge->extension != wm->xinput_opcode ||
        (ge->event_type != XCB_INPUT_RAW_KEY_PRESS && ge->event_type != XCB_INPUT_RAW_KEY_RELEASE)) return false;
    const xcb_input_raw_key_press_event_t *e = (const void *)event;
    xcb_keysym_t sym = xcb_key_symbols_get_keysym(wm->keys, (xcb_keycode_t)e->detail, 0);
    if (fg_double_tap_key(&wm->double_shift, sym == XK_Shift_L || sym == XK_Shift_R,
                          ge->event_type == XCB_INPUT_RAW_KEY_PRESS, e->time) && !wm->switcher)
        fg_toggle_agent();
    return true;
}

static void dispatch(struct WM *wm, xcb_generic_event_t *event)
{
    unsigned type = event->response_type & 0x7f;
    if (raw_key(wm, event)) return;
    if (wm->xinput_opcode && type == XCB_GE_GENERIC &&
        ((const xcb_ge_generic_event_t *)event)->extension == wm->xinput_opcode &&
        ((const xcb_ge_generic_event_t *)event)->event_type == XCB_INPUT_HIERARCHY &&
        (((const xcb_input_hierarchy_event_t *)event)->flags &
         (XCB_INPUT_HIERARCHY_MASK_SLAVE_ADDED | XCB_INPUT_HIERARCHY_MASK_SLAVE_ATTACHED |
          XCB_INPUT_HIERARCHY_MASK_DEVICE_ENABLED)))
        fg_x11_xkb_options_keyboard_added(); /* the trackpad preferences below see this event too */
    if (fg_x11_gestures_event(wm->gestures, event)) return;
    if (fg_x11_banners_event(wm->banners, event)) return;
    if (fg_x11_corners_event(wm->corners, event)) return;
    if (wm->switcher && (type == XCB_MOTION_NOTIFY || type == XCB_BUTTON_PRESS || type == XCB_EXPOSE)) {
        bool closed;
        bool used = fg_x11_switcher_event(wm->switcher, event, 0, -1, &closed);
        if (closed) wm->switcher = NULL;
        if (used) return;
    }
    if (wm->randr_event && (type == (unsigned)wm->randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY ||
                            type == (unsigned)wm->randr_event + XCB_RANDR_NOTIFY)) {
        update_outputs(wm);
        return;
    }
    switch (type) {
    case XCB_MAP_REQUEST: manage(wm, ((xcb_map_request_event_t *)event)->window, false); break;
    case XCB_CONFIGURE_REQUEST: configure(wm, (void *)event); break;
    case XCB_CONFIGURE_NOTIFY:
        if (!wm->randr_event && ((xcb_configure_notify_event_t *)event)->window == wm->root) update_outputs(wm);
        break;
    case XCB_DESTROY_NOTIFY: forget(wm, ((xcb_destroy_notify_event_t *)event)->window); break;
    case XCB_UNMAP_NOTIFY: {
        xcb_unmap_notify_event_t *e = (void *)event;
        struct Client *c = client_for(wm, e->window);
        if (e->event == wm->root && c) {
            if (!(event->response_type & 0x80) && c->pending_unmaps) { --c->pending_unmaps; break; }
            advance_opening(wm, c, 0, true);
            if (c->minimized) {
                c->minimized = false;
                publish_state(wm, c);
                xcb_delete_property(wm->c, c->id, wm->atoms[PREVIEW]);
            }
            xcb_delete_property(wm->c, e->window, wm->atoms[WM_STATE]);
            forget(wm, e->window);
        }
        break;
    }
    case XCB_CLIENT_MESSAGE: client_message(wm, (void *)event); break;
    case XCB_EXPOSE: {
        xcb_expose_event_t *e = (void *)event;
        if (e->count == 0) draw_bar(wm, client_for_bar(wm, e->window));
        break;
    }
    case XCB_LEAVE_NOTIFY: {
        struct Client *c = client_for_bar(wm, ((xcb_leave_notify_event_t *)event)->event);
        if (c) bar_hover(wm, c, FG_DECOR_NONE);
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *e = (void *)event;
        struct Client *c = client_for(wm, e->window);
        if (c && c->kind == PANEL && e->atom == wm->atoms[STRUT]) {
            read_strut(wm, c);
            update_outputs(wm);
        } else if (c && c->kind == APPLICATION && (e->atom == wm->atoms[WM_NAME] || e->atom == XCB_ATOM_WM_NAME)) {
            read_title(wm, c);
            draw_bar(wm, c);
            if (!c->pip && c->placement == FLOATING && fg_pip_title(c->title)) pip_enter(wm, c, false);
        } else if (c && c->kind == APPLICATION && e->atom == wm->atoms[MOTIF_HINTS]) {
            read_decorated(wm, c);
            if (c->placement != FLOATING) set_rect(wm, c, c->target);
            else { round_corners(wm, c); sync_bar(wm, c); }
        } else if (c && e->atom == wm->atoms[FRAME_EXTENTS]) {
            read_frame(wm, c);
            if (c->kind == APPLICATION) read_decorated(wm, c);
            if (c->placement != FLOATING) set_rect(wm, c, c->target);
            else round_corners(wm, c);
        }
        break;
    }
    case XCB_KEY_PRESS: case XCB_KEY_RELEASE: key(wm, (void *)event, type == XCB_KEY_PRESS); break;
    case XCB_BUTTON_PRESS: {
        xcb_button_press_event_t *e = (void *)event;
        struct Client *owner = client_for_bar(wm, e->event);
        if (owner) bar_press(wm, owner, e);
        else button(wm, e);
        break;
    }
    case XCB_MOTION_NOTIFY: {
        xcb_motion_notify_event_t *e = (void *)event;
        if (bar_travel(wm, e)) break;
        struct Client *owner = wm->drag.window ? NULL : client_for_bar(wm, e->event);
        if (owner) bar_hover(wm, owner, fg_x11_decor_button_at(&owner->decor, e->event_x, e->event_y));
        else motion(wm, e);
        break;
    }
    case XCB_BUTTON_RELEASE: {
        xcb_button_release_event_t *e = (void *)event;
        if (wm->bar_hold) wm->bar_hold = NULL;
        else if (wm->bar_press) bar_release(wm, e);
        else if (wm->drag.window) end_drag(wm, true, e->root_x, e->root_y);
        break;
    }
    case XCB_MAPPING_NOTIFY: xcb_refresh_keyboard_mapping(wm->keys, (void *)event); grab_keys(wm); break;
    }
}

struct XEvents {
    GSource source;
    struct WM *wm;
    GMainLoop *loop;
    GPollFD fd;
    xcb_generic_event_t *queued;
    int64_t frame_due;
};

/* Smart hide: tell the shell, per dock, when a window on the current workspace covers it. The dock keeps
 * its window at full size in its hiding modes, so its rect is where it shows. */
static void dock_overlap(struct WM *wm)
{
    for (struct Client *d = wm->clients; d; d = d->next) {
        if (!d->is_dock) continue;
        /* reach: how close to the screen edge the nearest overlapping window comes (the dock keeps room above
         * its bar for magnified icons, and a window crossing only that room does not cover the bar). */
        bool covered = false;
        int reach = 1000000;
        FgRect mon = monitor_at(wm, d->rect.x + d->rect.width / 2, d->rect.y + d->rect.height / 2);
        bool left = d->rect.x == mon.x && d->rect.height > d->rect.width;
        bool right = d->rect.x + d->rect.width == mon.x + mon.width && d->rect.height > d->rect.width;
        for (struct Client *c = wm->clients; c; c = c->next) {
            if (c->kind != APPLICATION || c->minimized || c->away) continue;
            FgRect r = c->rect;
            r.x += (int)c->frame[0];
            r.y += (int)c->frame[2];
            r.width -= (int)(c->frame[0] + c->frame[1]);
            r.height -= (int)(c->frame[2] + c->frame[3]);
            if (!(r.width > 0 && r.height > 0 && overlaps(r.x, r.x + r.width - 1, d->rect.x, d->rect.x + d->rect.width - 1) &&
                  overlaps(r.y, r.y + r.height - 1, d->rect.y, d->rect.y + d->rect.height - 1))) continue;
            covered = true;
            int gap = left ? MAX(r.x, d->rect.x) - d->rect.x
                    : right ? d->rect.x + d->rect.width - MIN(r.x + r.width, d->rect.x + d->rect.width)
                    : d->rect.y + d->rect.height - MIN(r.y + r.height, d->rect.y + d->rect.height);
            if (gap < reach) reach = gap;
        }
        if (d->dock_covered == reach) continue;
        d->dock_covered = reach;
        const char *output = "";
        int cx = d->rect.x + d->rect.width / 2, cy = d->rect.y + d->rect.height / 2;
        FgRect m = monitor_at(wm, cx, cy);
        for (int i = 0; i < wm->num_monitors && wm->monitor_names; ++i)
            if (wm->monitors[i].x == m.x && wm->monitors[i].y == m.y && wm->monitors[i].width == m.width &&
                wm->monitors[i].height == m.height) { output = wm->monitor_names[i]; break; }
        g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (bus && g_dbus_connection_emit_signal(bus, NULL, "/org/stillo/Shell", "org.stillo.Shell", "DockOverlap",
                                                 g_variant_new("(sbi)", output, covered, reach), NULL))
            g_dbus_connection_flush_sync(bus, NULL, NULL);
    }
}

static gboolean x_ready(GSource *source, gint *timeout)
{
    struct XEvents *x = (struct XEvents *)source;
    if (!x->queued) x->queued = xcb_poll_for_queued_event(x->wm->c);
    int64_t left = x->frame_due - fg_x11_milliseconds();
    *timeout = x->frame_due ? (left > 0 ? (int)left : 0) : -1;
    return x->queued || xcb_connection_has_error(x->wm->c) || *timeout == 0;
}

static gboolean x_pending(GSource *source)
{
    struct XEvents *x = (struct XEvents *)source;
    gint timeout;
    return x->fd.revents || x_ready(source, &timeout);
}

static gboolean x_dispatch(GSource *source, GSourceFunc callback, gpointer data)
{
    (void)callback;
    (void)data;
    struct XEvents *x = (struct XEvents *)source;
    xcb_generic_event_t *e = x->queued;
    x->queued = NULL;
    if (!e) e = xcb_poll_for_event(x->wm->c);
    while (e) {
        dispatch(x->wm, e);
        free(e);
        e = xcb_poll_for_event(x->wm->c);
    }
    dock_overlap(x->wm);
    int64_t now = fg_x11_milliseconds();
    if (!x->frame_due || now >= x->frame_due)
        x->frame_due = advance_motions(x->wm, false) ? now + 16 : 0;
    xcb_flush(x->wm->c);
    if (xcb_connection_has_error(x->wm->c)) g_main_loop_quit(x->loop);
    return G_SOURCE_CONTINUE;
}

static void run_events(struct WM *wm)
{
    static GSourceFuncs funcs = {.prepare = x_ready, .check = x_pending, .dispatch = x_dispatch};
    struct XEvents *x = (struct XEvents *)g_source_new(&funcs, sizeof(*x));
    x->wm = wm;
    x->loop = g_main_loop_new(NULL, FALSE);
    x->fd = (GPollFD){.fd = xcb_get_file_descriptor(wm->c), .events = G_IO_IN | G_IO_HUP | G_IO_ERR};
    g_source_add_poll((GSource *)x, &x->fd);
    g_source_attach((GSource *)x, NULL);
    g_main_loop_run(x->loop);
    g_source_destroy((GSource *)x);
    g_main_loop_unref(x->loop);
    free(x->queued);
    g_source_unref((GSource *)x);
}

/* Trackpad swipes: the shell's overview is the window it names "Stillo Applications". */
static bool gesture_overview_open(void *data)
{
    struct WM *wm = data;
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->title && strcmp(c->title, "Stillo Applications") == 0 && !c->away && !c->minimized) return true;
    return false;
}

static void gesture_toggle_overview(void *data)
{
    toggle_overview(data);
}

static void gesture_step_workspace(void *data, int delta)
{
    struct WM *wm = data;
    unsigned target = fg_workspace_step(&wm->ws, wm->ws.current, delta);
    /* A swipe stops at the first and last workspace rather than wrapping around. */
    if ((delta > 0 && target < wm->ws.current) || (delta < 0 && target > wm->ws.current)) return;
    switch_workspace(wm, target, XCB_CURRENT_TIME);
    xcb_flush(wm->c);
}

/* A hot corner does nothing over a fullscreen window, and only closes or locks an open overview. */
static void corner_action(void *data, int action, FgRect monitor)
{
    struct WM *wm = data;
    if (wm->switcher || wm->drag.window) return;
    if (gesture_overview_open(wm) && action != FG_ACT_OVERVIEW && action != FG_ACT_LOCK) return;
    for (struct Client *c = wm->clients; c; c = c->next)
        if (c->kind == APPLICATION && c->placement == FULLSCREEN && !c->minimized && !c->away &&
            c->rect.x < monitor.x + monitor.width && c->rect.x + c->rect.width > monitor.x &&
            c->rect.y < monitor.y + monitor.height && c->rect.y + c->rect.height > monitor.y) return;
    run_action(wm, action, XCB_CURRENT_TIME);
    xcb_flush(wm->c);
}

int fg_x11_run(void)
{
    struct WM wm = {0};
    bool ready = initialize(&wm);
    if (ready) {
        wm.banners = fg_x11_banners_new(wm.c, wm.root);
        wm.corners = fg_x11_corners_new(wm.c, wm.root, corner_action, &wm);
        arrange_corners(&wm);
        wm.gestures = fg_x11_gestures_new(wm.c, wm.root, (FgX11GestureActions){
            &wm, gesture_overview_open, gesture_toggle_overview, gesture_step_workspace});
        watch_raw_keys(&wm);
        fprintf(stderr, "Stillo: native Xorg WM ready, %d monitor(s)\n", wm.num_monitors);
        fg_start_shell();
        wm.restore = fg_session_restore_start();
        guint saver = g_timeout_add_seconds(2, snapshot, &wm);
        run_events(&wm);
        g_source_remove(saver);
        fg_session_flush();
        fg_session_free(wm.restore);
    }
    while (wm.clients) {
        struct Client *next = wm.clients->next;
        fg_x11_end_motion(&wm.renderer, &wm.clients->motion);
        fg_x11_drop_snapshot(&wm.renderer, &wm.clients->snapshot);
        free(wm.clients->app);
        free(wm.clients);
        wm.clients = next;
    }
    free(wm.monitors);
    fg_x11_gestures_free(wm.gestures);
    fg_x11_corners_free(wm.corners);
    g_clear_object(&wm.key_prefs);
    g_clear_object(&wm.desktop_prefs);
    if (wm.compositor > 0 && waitpid(wm.compositor, NULL, WNOHANG) == 0)
        kill(wm.compositor, SIGTERM);
    if (wm.keys) xcb_key_symbols_free(wm.keys);
    xcb_disconnect(wm.c);
    return ready ? 0 : 1;
}
