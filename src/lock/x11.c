/* The Xorg backend: an override-redirect window on every monitor with the keyboard and pointer grabbed.
 * Under them lies the supervisor's cover window, which stays when this process dies, so the desktop is not
 * shown while a new locker starts. Windows mapped later, such as notification pop-ups, are pushed below. */
#include "lock.h"
#include <cairo-xcb.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon-x11.h>

#define MAX_MONITORS 16
#define XC_LEFT_PTR 68

typedef struct {
    xcb_window_t window;
    int x, y, w, h; /* device pixels */
    FgView view;
} Monitor;

static xcb_connection_t *c;
static xcb_screen_t *screen;
static xcb_window_t cover;
static xcb_cursor_t cursor;
static Monitor monitors[MAX_MONITORS];
static int monitor_count;
static double scale = 1;
static GMainLoop *loop;
static int status = 1;
static bool keyboard_grabbed, pointer_grabbed;
static guint grab_timer, redraw_idle, raise_idle;
static uint8_t randr_event = 0;

static struct xkb_context *xkb;
static struct xkb_keymap *keymap;
static struct xkb_state *xkb_state;

static void draw(Monitor *m) {
    if (!m->window) return;
    m->view.scale = scale;
    m->view.width = (int)(m->w / scale);
    m->view.height = (int)(m->h / scale);
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, m->w, m->h);
    cairo_t *cr = cairo_create(image);
    fg_ui_draw(&m->view, cr);
    cairo_destroy(cr);
    xcb_visualtype_t *visual = NULL;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem && !visual; xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == screen->root_visual) { visual = v.data; break; }
    cairo_surface_t *window = cairo_xcb_surface_create(c, m->window, visual, m->w, m->h);
    cr = cairo_create(window);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(window);
    cairo_surface_destroy(window);
    cairo_surface_destroy(image);
    xcb_flush(c);
}

static gboolean redraw_now(gpointer data) {
    (void)data;
    redraw_idle = 0;
    for (int i = 0; i < monitor_count; i++) draw(&monitors[i]);
    return G_SOURCE_REMOVE;
}

static void redraw_all(void) {
    if (!redraw_idle) redraw_idle = g_idle_add(redraw_now, NULL);
}

/* Keep the cover and then our windows on top of everything. */
static gboolean raise_now(gpointer data) {
    (void)data;
    raise_idle = 0;
    /* Our windows go to the top and the cover right below them, so raising never obscures our own
     * windows (which would report a visibility change and raise again). */
    uint32_t above[] = {XCB_STACK_MODE_ABOVE};
    for (int i = 0; i < monitor_count; i++) xcb_configure_window(c, monitors[i].window, XCB_CONFIG_WINDOW_STACK_MODE, above);
    if (cover && monitor_count) {
        uint32_t below[] = {monitors[0].window, XCB_STACK_MODE_BELOW};
        xcb_configure_window(c, cover, XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, below);
    }
    xcb_flush(c);
    return G_SOURCE_REMOVE;
}

static void raise_soon(void) {
    if (!raise_idle) raise_idle = g_idle_add(raise_now, NULL);
}

static bool ours(xcb_window_t w) {
    if (w == cover) return true;
    for (int i = 0; i < monitor_count; i++) if (monitors[i].window == w) return true;
    return false;
}

static double read_scale(void) {
    /* Xft.dpi from the resource database, as GTK and Qt read it; Stillo publishes it for larger interfaces. */
    xcb_intern_atom_reply_t *atom = xcb_intern_atom_reply(c, xcb_intern_atom(c, 1, 16, "RESOURCE_MANAGER"), NULL);
    if (!atom) return 1;
    xcb_get_property_reply_t *prop = xcb_get_property_reply(c,
        xcb_get_property(c, 0, screen->root, atom->atom, XCB_ATOM_STRING, 0, 65536), NULL);
    free(atom);
    double result = 1;
    if (prop) {
        int length = xcb_get_property_value_length(prop);
        g_autofree char *text = g_strndup(xcb_get_property_value(prop), (gsize)length);
        char *dpi = strstr(text, "Xft.dpi:");
        if (dpi) {
            double value = g_ascii_strtod(dpi + 8, NULL);
            if (value >= 96) result = CLAMP(value / 96.0, 1, 3);
        }
        free(prop);
    }
    return result;
}

static void destroy_windows(void) {
    for (int i = 0; i < monitor_count; i++) {
        xcb_destroy_window(c, monitors[i].window);
        fg_ui_view_clear(&monitors[i].view);
    }
    monitor_count = 0;
}

static void add_monitor(int x, int y, int w, int h, const char *name) {
    if (monitor_count >= MAX_MONITORS || w <= 0 || h <= 0) return;
    Monitor *m = &monitors[monitor_count++];
    memset(m, 0, sizeof(*m));
    m->x = x; m->y = y; m->w = w; m->h = h;
    m->view.name = g_strdup(name);
    m->window = xcb_generate_id(c);
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_CURSOR;
    uint32_t values[] = {0x152329, 1,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
        XCB_EVENT_MASK_VISIBILITY_CHANGE, cursor};
    xcb_create_window(c, XCB_COPY_FROM_PARENT, m->window, screen->root, (int16_t)x, (int16_t)y, (uint16_t)w,
                      (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, values);
    static const char title[] = "stillo-lock";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, m->window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                        sizeof(title) - 1, title);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, m->window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof("stillo-lock\0stillo-lock"), "stillo-lock\0stillo-lock");
    xcb_map_window(c, m->window);
}

static void build_windows(void) {
    destroy_windows();
    scale = read_scale();
    xcb_randr_get_monitors_reply_t *reply = xcb_randr_get_monitors_reply(c,
        xcb_randr_get_monitors(c, screen->root, 1), NULL);
    if (reply) {
        int total = xcb_randr_get_monitors_monitors_length(reply), index = -1;
        for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(reply); it.rem;
             xcb_randr_monitor_info_next(&it)) {
            xcb_randr_monitor_info_t *info = it.data;
            index++;
            /* A mirrored or nested monitor lies inside another one: one window there is enough, and two
             * overlapping windows would each report the other as covering it and raise forever. */
            bool inside = false;
            int other = 0;
            for (xcb_randr_monitor_info_iterator_t o = xcb_randr_get_monitors_monitors_iterator(reply);
                 o.rem && !inside && other < total; xcb_randr_monitor_info_next(&o), other++) {
                xcb_randr_monitor_info_t *m = o.data;
                if (other == index) continue;
                bool contained = info->x >= m->x && info->y >= m->y && info->x + info->width <= m->x + m->width &&
                                 info->y + info->height <= m->y + m->height;
                bool same = info->x == m->x && info->y == m->y && info->width == m->width && info->height == m->height;
                inside = contained && (!same || other < index);
            }
            if (inside) continue;
            g_autofree char *name = NULL;
            xcb_get_atom_name_reply_t *atom = xcb_get_atom_name_reply(c, xcb_get_atom_name(c, info->name), NULL);
            if (atom) {
                name = g_strndup(xcb_get_atom_name_name(atom), (gsize)xcb_get_atom_name_name_length(atom));
                free(atom);
            }
            add_monitor(info->x, info->y, info->width, info->height, name);
            if (info->primary && monitor_count > 1) {
                /* RandR's primary leads unless Stillo's preferred display says otherwise. */
                Monitor first = monitors[0];
                monitors[0] = monitors[monitor_count - 1];
                monitors[monitor_count - 1] = first;
            }
        }
        free(reply);
    }
    if (!monitor_count) add_monitor(0, 0, screen->width_in_pixels, screen->height_in_pixels, NULL);
    FgView *views[MAX_MONITORS];
    for (int i = 0; i < monitor_count; i++) views[i] = &monitors[i].view;
    fg_ui_choose_primary(views, monitor_count);
    if (cover) {
        uint32_t size[] = {0, 0, screen->width_in_pixels, screen->height_in_pixels};
        xcb_configure_window(c, cover, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                             XCB_CONFIG_WINDOW_HEIGHT, size);
    }
    raise_now(NULL);
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_POINTER_ROOT, monitors[0].window, XCB_CURRENT_TIME);
    xcb_flush(c);
}

/* Grab until it works: a menu or another client may hold the keyboard for a moment. Meanwhile input focus
 * is on our window and the cover hides the desktop. */
static gboolean grab(gpointer data) {
    (void)data;
    if (!monitor_count) return G_SOURCE_CONTINUE;
    xcb_window_t w = monitors[0].window;
    if (!keyboard_grabbed) {
        xcb_grab_keyboard_reply_t *r = xcb_grab_keyboard_reply(c,
            xcb_grab_keyboard(c, 1, w, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), NULL);
        keyboard_grabbed = r && r->status == XCB_GRAB_STATUS_SUCCESS;
        free(r);
    }
    if (!pointer_grabbed) {
        xcb_grab_pointer_reply_t *r = xcb_grab_pointer_reply(c, xcb_grab_pointer(c, 1, w,
            XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
            XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, cursor, XCB_CURRENT_TIME), NULL);
        pointer_grabbed = r && r->status == XCB_GRAB_STATUS_SUCCESS;
        free(r);
    }
    if (keyboard_grabbed && pointer_grabbed) {
        grab_timer = 0;
        return G_SOURCE_REMOVE;
    }
    xcb_set_input_focus(c, XCB_INPUT_FOCUS_POINTER_ROOT, w, XCB_CURRENT_TIME);
    xcb_flush(c);
    return G_SOURCE_CONTINUE;
}

static Monitor *monitor_of(xcb_window_t w) {
    for (int i = 0; i < monitor_count; i++) if (monitors[i].window == w) return &monitors[i];
    return NULL;
}

/* Name the active layout when there is more than one to switch between. */
static void report_layout(void) {
    if (!xkb_state) return;
    fg_ui_set_layout(keymap, xkb_state_serialize_layout(xkb_state, XKB_STATE_LAYOUT_EFFECTIVE));
}

/* The password field follows the pointer to the monitor it is moved to; resting where it was does not count. */
static void activate_at(int x, int y) {
    static bool started;
    static int from_x, from_y;
    if (!started) {
        started = true;
        from_x = x;
        from_y = y;
        return;
    }
    if (abs(x - from_x) + abs(y - from_y) < 24) return;
    FgView *views[MAX_MONITORS];
    Monitor *target = NULL;
    for (int i = 0; i < monitor_count; i++) {
        Monitor *m = &monitors[i];
        views[i] = &m->view;
        if (x >= m->x && y >= m->y && x < m->x + m->w && y < m->y + m->h) target = m;
    }
    if (target && fg_ui_activate(&target->view, views, monitor_count)) redraw_all();
}

static void key(xcb_key_press_event_t *e, bool pressed) {
    if (!xkb_state) return;
    if (pressed) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, e->detail);
        uint32_t codepoint = xkb_state_key_get_utf32(xkb_state, e->detail);
        bool ctrl = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        fg_ui_key(sym, codepoint, ctrl);
    }
    xkb_state_update_key(xkb_state, e->detail, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    fg_ui_set_caps_lock(xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0);
    report_layout();
}

static void handle(xcb_generic_event_t *event) {
    uint8_t type = event->response_type & 0x7f;
    if (randr_event && type == randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
        build_windows();
        redraw_all();
        return;
    }
    switch (type) {
    case XCB_EXPOSE: {
        xcb_expose_event_t *e = (xcb_expose_event_t *)event;
        if (e->count == 0 && monitor_of(e->window)) redraw_all();
        break;
    }
    case XCB_KEY_PRESS:
        key((xcb_key_press_event_t *)event, true);
        break;
    case XCB_KEY_RELEASE:
        key((xcb_key_press_event_t *)event, false);
        break;
    case XCB_MOTION_NOTIFY: {
        xcb_motion_notify_event_t *e = (xcb_motion_notify_event_t *)event;
        activate_at(e->root_x, e->root_y);
        break;
    }
    case XCB_BUTTON_RELEASE: {
        /* Root coordinates: with the pointer grabbed, events may arrive on the grab window. */
        xcb_button_release_event_t *e = (xcb_button_release_event_t *)event;
        if (e->detail != 1) break;
        for (int i = 0; i < monitor_count; i++) {
            Monitor *m = &monitors[i];
            if (e->root_x >= m->x && e->root_y >= m->y && e->root_x < m->x + m->w && e->root_y < m->y + m->h) {
                fg_ui_click(&m->view, (e->root_x - m->x) / scale, (e->root_y - m->y) / scale);
                break;
            }
        }
        break;
    }
    case XCB_VISIBILITY_NOTIFY: {
        xcb_visibility_notify_event_t *e = (xcb_visibility_notify_event_t *)event;
        if (e->state != XCB_VISIBILITY_UNOBSCURED) raise_soon();
        break;
    }
    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)event;
        if (!ours(e->window)) raise_soon();
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)event;
        if (!ours(e->window)) raise_soon();
        break;
    }
    default:
        break;
    }
}

typedef struct {
    GSource source;
    gpointer tag;
    xcb_generic_event_t *pending;
} XcbSource;

static gboolean source_prepare(GSource *source, gint *timeout) {
    XcbSource *s = (XcbSource *)source;
    *timeout = -1;
    xcb_flush(c);
    if (!s->pending) s->pending = xcb_poll_for_queued_event(c);
    return s->pending != NULL;
}

static gboolean source_check(GSource *source) {
    XcbSource *s = (XcbSource *)source;
    return s->pending || (g_source_query_unix_fd(source, s->tag) & (G_IO_IN | G_IO_HUP | G_IO_ERR));
}

static gboolean source_dispatch(GSource *source, GSourceFunc callback, gpointer data) {
    (void)callback; (void)data;
    XcbSource *s = (XcbSource *)source;
    xcb_generic_event_t *event = s->pending;
    s->pending = NULL;
    if (!event) event = xcb_poll_for_event(c);
    while (event) {
        handle(event);
        free(event);
        event = xcb_poll_for_event(c);
    }
    if (xcb_connection_has_error(c)) {
        g_warning("Lost the X display");
        g_main_loop_quit(loop);
        return G_SOURCE_REMOVE;
    }
    xcb_flush(c);
    return G_SOURCE_CONTINUE;
}

static GSourceFuncs source_funcs = {source_prepare, source_check, source_dispatch, NULL, NULL, NULL};

static void unlock(void) {
    xcb_ungrab_keyboard(c, XCB_CURRENT_TIME);
    xcb_ungrab_pointer(c, XCB_CURRENT_TIME);
    destroy_windows();
    xcb_flush(c);
    status = FG_LOCK_UNLOCKED;
    g_main_loop_quit(loop);
}

int fg_x11_run(void) {
    c = xcb_connect(NULL, NULL);
    if (!c || xcb_connection_has_error(c)) return FG_LOCK_CANNOT;
    screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    const char *cover_id = g_getenv("STILLO_LOCK_COVER");
    cover = cover_id ? (xcb_window_t)strtoul(cover_id, NULL, 10) : XCB_NONE;

    xcb_font_t font = xcb_generate_id(c);
    xcb_open_font(c, font, strlen("cursor"), "cursor");
    cursor = xcb_generate_id(c);
    xcb_create_glyph_cursor(c, cursor, font, font, XC_LEFT_PTR, XC_LEFT_PTR + 1, 0, 0, 0, 0xffff, 0xffff, 0xffff);
    xcb_close_font(c, font);

    xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (xkb_x11_setup_xkb_extension(c, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
                                    XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, NULL, NULL, NULL, NULL)) {
        int32_t device = xkb_x11_get_core_keyboard_device_id(c);
        keymap = xkb_x11_keymap_new_from_device(xkb, c, device, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (keymap) xkb_state = xkb_x11_state_new_from_device(keymap, c, device);
    }
    if (!xkb_state) {
        g_warning("Could not read the keyboard layout");
        return 1;
    }
    fg_ui_set_caps_lock(xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0);
    report_layout();

    const xcb_query_extension_reply_t *randr = xcb_get_extension_data(c, &xcb_randr_id);
    if (randr && randr->present) {
        randr_event = randr->first_event;
        xcb_randr_select_input(c, screen->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
    }
    uint32_t root_mask[] = {XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY};
    xcb_change_window_attributes(c, screen->root, XCB_CW_EVENT_MASK, root_mask);

    fg_ui_redraw = redraw_all;
    fg_ui_unlock = unlock;
    build_windows();
    loop = g_main_loop_new(NULL, FALSE);
    if (grab(NULL) != G_SOURCE_REMOVE) grab_timer = g_timeout_add(100, grab, NULL);
    XcbSource *source = (XcbSource *)g_source_new(&source_funcs, sizeof(XcbSource));
    source->tag = g_source_add_unix_fd(&source->source, xcb_get_file_descriptor(c), G_IO_IN | G_IO_HUP | G_IO_ERR);
    g_source_attach(&source->source, NULL);
    redraw_all();
    g_main_loop_run(loop);
    if (status == FG_LOCK_UNLOCKED) xcb_disconnect(c);
    return status;
}
