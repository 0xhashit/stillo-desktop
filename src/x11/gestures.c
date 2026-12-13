#define _POSIX_C_SOURCE 200809L
/* Trackpad gestures in the Xorg session. The window manager grabs XInput 2.4 swipes on the root window
 * while any gesture is on in Settings > Trackpad & Mouse, and judges them with the same tracker as the
 * Wayland compositor: up opens the overview, down closes it, sideways changes workspace, with momentum
 * deciding where a released swipe lands. Xorg has no compositor-owned scene to move with the fingers, so
 * the action runs when they lift, with the overview's and workspaces' usual animation.
 *
 * It also applies the trackpad and mouse preferences through the libinput driver's device properties. */
#include "gestures.h"
#include "../core/gesture.h"
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xinput.h>

struct FgX11Gestures {
    xcb_connection_t *c;
    xcb_window_t root;
    uint8_t opcode;
    FgX11GestureActions act;
    bool grabbed, claimed;
    FgSwipe swipe;
    double base;
    GSettings *desktop, *touchpad, *mouse;
    int test_fd;
    guint test_watch;
    GString *test_line;
};

static double fixed(xcb_input_fp1616_t v) {
    return v / 65536.0;
}

static GSettings *open_schema(const char *id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

/* ---- Grabbing swipes only while a gesture wants them, so apps keep them otherwise ---- */

static void grab(FgX11Gestures *g) {
    FgGestureFingers want = fg_gesture_fingers_setting();
    bool wanted = want.overview || want.workspace;
    if (wanted == g->grabbed)
        return;
    uint32_t any = XCB_INPUT_MODIFIER_MASK_ANY;
    if (wanted) {
        /* Swipe begin, update and end are event types 30 to 32: bits that span two mask words. */
        uint32_t mask[2] = {1u << XCB_INPUT_GESTURE_SWIPE_BEGIN | 1u << XCB_INPUT_GESTURE_SWIPE_UPDATE,
                            1u << (XCB_INPUT_GESTURE_SWIPE_END - 32)};
        xcb_input_xi_passive_grab_device_reply_t *reply = xcb_input_xi_passive_grab_device_reply(
            g->c,
            xcb_input_xi_passive_grab_device(g->c, XCB_CURRENT_TIME, g->root, XCB_NONE, 0,
                                             XCB_INPUT_DEVICE_ALL_MASTER, 1, 2,
                                             XCB_INPUT_GRAB_TYPE_GESTURE_SWIPE_BEGIN,
                                             XCB_INPUT_GRAB_MODE_22_ASYNC, XCB_INPUT_GRAB_MODE_22_ASYNC, 0,
                                             mask, &any),
            NULL);
        g->grabbed = reply != NULL;
        if (!reply)
            g_warning("Stillo: could not grab trackpad swipes");
        free(reply);
    } else {
        xcb_input_xi_passive_ungrab_device(g->c, g->root, 0, XCB_INPUT_DEVICE_ALL_MASTER, 1,
                                           XCB_INPUT_GRAB_TYPE_GESTURE_SWIPE_BEGIN, &any);
        g->grabbed = false;
    }
    xcb_flush(g->c);
}

/* ---- Swipes ---- */

static void begin(FgX11Gestures *g, unsigned fingers, int64_t now) {
    FgGestureFingers want = fg_gesture_fingers_setting();
    g->claimed = fg_swipe_claims(want, fingers);
    fg_swipe_begin(&g->swipe, want, fingers, now);
}

static void update(FgX11Gestures *g, double dx, double dy, int64_t now) {
    if (!g->claimed || g->swipe.kind == FG_SWIPE_IGNORED)
        return;
    if (!fg_swipe_update(&g->swipe, dx, dy, now) || g->swipe.kind != FG_SWIPE_OVERVIEW)
        return;
    /* Up opens a closed overview, down closes an open one. */
    bool open = g->act.overview_open(g->act.data);
    if ((g->swipe.progress > 0) == open)
        g->swipe.kind = FG_SWIPE_IGNORED;
    g->base = open;
}

static void end(FgX11Gestures *g, bool cancelled) {
    FgSwipe *s = &g->swipe;
    if (!g->claimed || cancelled)
        return;
    g->claimed = false;
    if (s->kind == FG_SWIPE_WORKSPACE) {
        int step = fg_swipe_target(s, -1, 1);
        if (step)
            g->act.step_workspace(g->act.data, step);
    } else if (s->kind == FG_SWIPE_OVERVIEW) {
        FgSwipe whole = *s;
        whole.progress = g->base + s->progress;
        bool open = fg_swipe_target(&whole, 0, 1) == 1;
        if (open != (g->base >= 0.5))
            g->act.toggle_overview(g->act.data);
    }
}

/* ---- Trackpad and mouse preferences through the libinput driver ---- */

static xcb_atom_t atom(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, true, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_NONE;
    free(r);
    return a;
}

static bool has(const xcb_atom_t *list, int count, xcb_atom_t wanted) {
    for (int i = 0; wanted != XCB_NONE && i < count; ++i)
        if (list[i] == wanted)
            return true;
    return false;
}

static void set_flag(FgX11Gestures *g, xcb_input_device_id_t id, const xcb_atom_t *list, int count, xcb_atom_t prop,
                     bool value) {
    if (!has(list, count, prop))
        return;
    uint8_t v = value;
    xcb_input_xi_change_property(g->c, id, XCB_PROP_MODE_REPLACE, 8, prop, XCB_ATOM_INTEGER, 1, &v);
}

static void apply_pointing(FgX11Gestures *g) {
    if (!g->touchpad || !g->mouse)
        return;
    xcb_atom_t tapping = atom(g->c, "libinput Tapping Enabled"), drag = atom(g->c, "libinput Tapping Drag Enabled"),
               natural = atom(g->c, "libinput Natural Scrolling Enabled"),
               typing = atom(g->c, "libinput Disable While Typing Enabled"), speed = atom(g->c, "libinput Accel Speed"),
               float_type = atom(g->c, "FLOAT");
    if (natural == XCB_NONE && speed == XCB_NONE)
        return; /* not the libinput driver */
    xcb_input_xi_query_device_reply_t *devices =
        xcb_input_xi_query_device_reply(g->c, xcb_input_xi_query_device(g->c, XCB_INPUT_DEVICE_ALL), NULL);
    if (!devices)
        return;
    for (xcb_input_xi_device_info_iterator_t it = xcb_input_xi_query_device_infos_iterator(devices); it.rem;
         xcb_input_xi_device_info_next(&it)) {
        if (it.data->type != XCB_INPUT_DEVICE_TYPE_SLAVE_POINTER)
            continue;
        xcb_input_device_id_t id = it.data->deviceid;
        xcb_input_xi_list_properties_reply_t *props =
            xcb_input_xi_list_properties_reply(g->c, xcb_input_xi_list_properties(g->c, id), NULL);
        if (!props)
            continue;
        const xcb_atom_t *list = xcb_input_xi_list_properties_properties(props);
        int count = xcb_input_xi_list_properties_properties_length(props);
        bool trackpad = has(list, count, tapping);
        GSettings *prefs = trackpad ? g->touchpad : g->mouse;
        if (trackpad) {
            set_flag(g, id, list, count, tapping, g_settings_get_boolean(prefs, "tap-to-click"));
            set_flag(g, id, list, count, drag, g_settings_get_boolean(prefs, "tap-and-drag"));
            set_flag(g, id, list, count, typing, g_settings_get_boolean(prefs, "disable-while-typing"));
        }
        set_flag(g, id, list, count, natural, g_settings_get_boolean(prefs, "natural-scroll"));
        if (has(list, count, speed) && float_type != XCB_NONE) {
            float value = (float)CLAMP(g_settings_get_double(prefs, "speed"), -1., 1.);
            xcb_input_xi_change_property(g->c, id, XCB_PROP_MODE_REPLACE, 32, speed, float_type, 1, &value);
        }
        free(props);
    }
    free(devices);
    xcb_flush(g->c);
}

static void pointing_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings;
    (void)key;
    apply_pointing(data);
}

static void desktop_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings;
    if (g_str_has_prefix(key, "gesture-"))
        grab(data);
}

/* ---- STILLO_TEST_GESTURES: a FIFO of "begin N", "update DX DY", "end" and "cancel" lines, so a lab
 * without a trackpad can drive the same code. ---- */

static gboolean test_readable(gint fd, GIOCondition condition, gpointer data) {
    (void)condition;
    FgX11Gestures *g = data;
    char buffer[512];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (buffer[i] != '\n') {
                g_string_append_c(g->test_line, buffer[i]);
                continue;
            }
            const char *line = g->test_line->str;
            int64_t now = g_get_monotonic_time();
            unsigned fingers;
            double dx, dy;
            if (sscanf(line, "begin %u", &fingers) == 1)
                begin(g, fingers, now);
            else if (sscanf(line, "update %lf %lf", &dx, &dy) == 2)
                update(g, dx, dy, now);
            else if (g_str_has_prefix(line, "end") || g_str_has_prefix(line, "cancel"))
                end(g, line[0] == 'c');
            g_string_truncate(g->test_line, 0);
        }
    }
    return G_SOURCE_CONTINUE;
}

static void test_open(FgX11Gestures *g) {
    const char *path = g_getenv("STILLO_TEST_GESTURES");
    g->test_fd = -1;
    if (!path || !*path)
        return;
    g->test_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (g->test_fd < 0) {
        g_warning("Stillo gestures: cannot open %s: %s", path, g_strerror(errno));
        return;
    }
    g->test_line = g_string_new(NULL);
    g->test_watch = g_unix_fd_add(g->test_fd, G_IO_IN, test_readable, g);
    g_message("Stillo gestures: reading test swipes from %s", path);
}

/* ---- Setup and events ---- */

FgX11Gestures *fg_x11_gestures_new(xcb_connection_t *c, xcb_window_t root, FgX11GestureActions actions) {
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_input_id);
    if (!ext || !ext->present)
        return NULL;
    xcb_input_xi_query_version_reply_t *version =
        xcb_input_xi_query_version_reply(c, xcb_input_xi_query_version(c, 2, 4), NULL);
    bool gestures = version && (version->major_version > 2 ||
                                (version->major_version == 2 && version->minor_version >= 4));
    free(version);
    FgX11Gestures *g = g_new0(FgX11Gestures, 1);
    g->c = c;
    g->root = root;
    g->opcode = ext->major_opcode;
    g->act = actions;
    g->touchpad = open_schema("org.gnome.desktop.peripherals.touchpad");
    g->mouse = open_schema("org.gnome.desktop.peripherals.mouse");
    g->desktop = open_schema("org.stillo.desktop");
    if (g->touchpad)
        g_signal_connect(g->touchpad, "changed", G_CALLBACK(pointing_changed), g);
    if (g->mouse)
        g_signal_connect(g->mouse, "changed", G_CALLBACK(pointing_changed), g);
    /* A trackpad or mouse plugged in later gets the preferences too. */
    struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } hierarchy = {{XCB_INPUT_DEVICE_ALL, 1}, XCB_INPUT_XI_EVENT_MASK_HIERARCHY};
    xcb_input_xi_select_events(c, root, 1, &hierarchy.head);
    apply_pointing(g);
    test_open(g);
    if (gestures) {
        if (g->desktop)
            g_signal_connect(g->desktop, "changed", G_CALLBACK(desktop_changed), g);
        grab(g);
    } else {
        g_message("Stillo: the X server has no XInput 2.4, so trackpad swipes stay with the apps");
    }
    return g;
}

bool fg_x11_gestures_event(FgX11Gestures *g, const xcb_generic_event_t *event) {
    if (!g || (event->response_type & 0x7f) != XCB_GE_GENERIC)
        return false;
    const xcb_ge_generic_event_t *ge = (const xcb_ge_generic_event_t *)event;
    if (ge->extension != g->opcode)
        return false;
    switch (ge->event_type) {
    case XCB_INPUT_GESTURE_SWIPE_BEGIN: {
        const xcb_input_gesture_swipe_begin_event_t *e = (const void *)event;
        begin(g, e->detail, (int64_t)e->time * 1000);
        update(g, fixed(e->delta_x), fixed(e->delta_y), (int64_t)e->time * 1000);
        return true;
    }
    case XCB_INPUT_GESTURE_SWIPE_UPDATE: {
        const xcb_input_gesture_swipe_update_event_t *e = (const void *)event;
        update(g, fixed(e->delta_x), fixed(e->delta_y), (int64_t)e->time * 1000);
        return true;
    }
    case XCB_INPUT_GESTURE_SWIPE_END: {
        const xcb_input_gesture_swipe_end_event_t *e = (const void *)event;
        end(g, e->flags & XCB_INPUT_GESTURE_SWIPE_EVENT_FLAGS_GESTURE_SWIPE_CANCELLED);
        return true;
    }
    case XCB_INPUT_HIERARCHY:
        apply_pointing(g);
        return true;
    default:
        return false;
    }
}

void fg_x11_gestures_free(FgX11Gestures *g) {
    if (!g)
        return;
    g_clear_object(&g->touchpad);
    g_clear_object(&g->mouse);
    g_clear_object(&g->desktop);
    if (g->test_watch)
        g_source_remove(g->test_watch);
    if (g->test_fd >= 0)
        close(g->test_fd);
    if (g->test_line)
        g_string_free(g->test_line, TRUE);
    g_free(g);
}
