#define _POSIX_C_SOURCE 200809L
/* Trackpad gestures. Three or four fingers (Settings > Trackpad & Mouse) swipe up to open the overview,
 * down to close it, and sideways between workspaces. The overview cards and the workspaces follow the
 * fingers one to one; when the fingers lift, the swipe settles where its momentum carries it, on a spring
 * that starts at the fingers' speed. Swipes with other finger counts, pinches and holds go to the app
 * under the pointer through pointer-gestures-v1.
 *
 * This file also applies the trackpad and mouse preferences (tap to click, natural scrolling, speed,
 * disable while typing) to libinput devices. */
#include "motion.h"
#include "../core/gesture.h"
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <gio/gio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <wlr/config.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/util/log.h>
#if WLR_HAS_LIBINPUT_BACKEND
#include <libinput.h>
#include <wlr/backend/libinput.h>
#endif

enum Follow { FOLLOW_NONE, FOLLOW_OVERVIEW, FOLLOW_LIBRARY, FOLLOW_OVERVIEW_STEP, FOLLOW_WORKSPACE };

struct Device {
    struct wl_list link;
    struct wlr_input_device *device;
    struct wl_listener destroy;
};

struct Gestures {
    struct Desktop *desktop;
    struct wlr_pointer_gestures_v1 *protocol;
    bool claimed;        /* the swipe in progress is the desktop's, not the app's */
    FgSwipe swipe;
    enum Follow follow;
    double base;         /* overview: how open it was when the swipe took it over */
    /* Workspaces: the one the swipe started on, how far it may go each way, and the release glide. */
    unsigned from;
    int lo, hi, width, target;
    double shown;
    bool gliding;
    FgGlide glide;
    /* Trackpad and mouse preferences, polled because the compositor runs no GLib main loop. */
    struct wl_list devices;
    struct wl_event_source *poll;
    char applied[256];
    /* STILLO_TEST_GESTURES names a FIFO of "begin N", "update DX DY", "end" and "cancel" lines, plus "warp X Y",
     * "press" and "release" for the pointer, "key NAME [down|up]" for a keyboard, so a lab without a trackpad can drive the same code, and
     * "lose-renderer" to act out a GPU reset. */
    struct wl_event_source *test_source;
    int test_fd;
    GString *test_line;
    struct wl_listener swipe_begin, swipe_update, swipe_end, pinch_begin, pinch_update, pinch_end,
        hold_begin, hold_end;
};

static int64_t usec(uint32_t msec) {
    return (int64_t)msec * 1000;
}

/* ---- Workspaces ---- */

static int layout_width(struct Desktop *d) {
    struct wlr_box box;
    wlr_output_layout_get_box(d->layout, NULL, &box);
    return MAX(1, box.width);
}

static void slide_start(struct Gestures *g) {
    struct Desktop *d = g->desktop;
    fg_wl_motion_cancel_all(d);
    d->drag = NULL;
    fg_wl_snap_preview(d, FG_ZONE_NONE, 0, 0, NULL);
    g->from = d->ws.current;
    g->lo = g->from > 0 ? -1 : 0;
    g->hi = g->from + 1 < d->ws.count ? 1 : 0;
    g->width = layout_width(d);
    g->shown = 0;
    g->follow = FOLLOW_WORKSPACE;
    /* Windows slide away under the pointer: let the one it was over go. */
    wlr_seat_pointer_notify_clear_focus(d->seat);
}

static void slide_show(struct Gestures *g, double offset) {
    g->shown = offset;
    if (fg_motion_enabled())
        fg_wl_workspace_slide(g->desktop, g->from, offset, g->width);
}

static void slide_finish(struct Gestures *g) {
    struct Desktop *d = g->desktop;
    int target = g->target;
    g->gliding = false;
    g->follow = FOLLOW_NONE;
    /* Put the workspaces back and switch in one go, so no frame shows the old one in between. */
    fg_wl_workspace_slide(d, g->from, 0., g->width);
    if (target && !d->locked)
        fg_wl_switch_workspace(d, g->from + target);
    else
        fg_wl_refocus(d);
}

void fg_wl_gestures_cancel(struct Desktop *d) {
    struct Gestures *g = d->gestures;
    if (!g || g->follow != FOLLOW_WORKSPACE)
        return;
    g->gliding = false;
    g->follow = FOLLOW_NONE;
    g->swipe.kind = FG_SWIPE_IGNORED; /* the fingers still on the pad no longer move anything */
    fg_wl_workspace_slide(d, g->from, 0., g->width);
}

bool fg_wl_gestures_frame(struct Desktop *d, int64_t now) {
    struct Gestures *g = d->gestures;
    if (!g || !g->gliding)
        return false;
    bool done;
    double at = fg_glide_at(&g->glide, now, &done);
    if (done) {
        slide_finish(g);
        return false;
    }
    slide_show(g, at);
    return true;
}

/* ---- One swipe ---- */

static void decided(struct Gestures *g) {
    struct Desktop *d = g->desktop;
    FgSwipe *s = &g->swipe;
    if (s->kind == FG_SWIPE_WORKSPACE) {
        if (d->overview || d->ws.count < 2) {
            s->kind = FG_SWIPE_IGNORED;
            return;
        }
        slide_start(g);
        return;
    }
    if (s->kind != FG_SWIPE_OVERVIEW)
        return;
    bool open = fg_wl_overview_shown(d);
    /* Up opens a closed overview and down closes an open one; the other way does nothing. */
    if ((s->progress > 0) == open) {
        s->kind = FG_SWIPE_IGNORED;
        return;
    }
    if (!fg_motion_enabled()) {
        g->follow = FOLLOW_OVERVIEW_STEP;
        g->base = open;
        return;
    }
    g->base = fg_wl_overview_follow_begin(d);
    if (g->base < 0) {
        /* No windows: the shell's library opens instead, once the swipe is far enough. */
        g->follow = FOLLOW_LIBRARY;
        g->base = 0;
        return;
    }
    g->follow = FOLLOW_OVERVIEW;
}

static void begin(struct Gestures *g, unsigned fingers, int64_t now) {
    if (g->gliding)
        slide_finish(g); /* a new swipe during a glide lands the last one first */
    fg_swipe_begin(&g->swipe, fg_gesture_fingers_setting(), fingers, now);
    g->follow = FOLLOW_NONE;
}

static void update(struct Gestures *g, double dx, double dy, int64_t now) {
    struct Desktop *d = g->desktop;
    FgSwipe *s = &g->swipe;
    if (d->locked || s->kind == FG_SWIPE_IGNORED)
        return;
    if (fg_swipe_update(s, dx, dy, now))
        decided(g);
    switch (g->follow) {
    case FOLLOW_WORKSPACE:
        slide_show(g, fg_swipe_resist(s->progress, g->lo, g->hi));
        break;
    case FOLLOW_OVERVIEW:
        fg_wl_overview_follow(d, fg_swipe_resist(g->base + s->progress, 0., 1.));
        break;
    default:
        break;
    }
}

static void end(struct Gestures *g, bool cancelled, int64_t now) {
    (void)now;
    struct Desktop *d = g->desktop;
    FgSwipe *s = &g->swipe;
    enum Follow follow = g->follow;
    if (d->locked) {
        if (follow == FOLLOW_WORKSPACE)
            fg_wl_gestures_cancel(d);
        g->follow = FOLLOW_NONE;
        return;
    }
    if (follow == FOLLOW_WORKSPACE) {
        g->target = cancelled ? 0 : fg_swipe_target(s, g->lo, g->hi);
        if (!fg_motion_enabled()) {
            slide_finish(g);
            return;
        }
        fg_glide_start(&g->glide, g->shown, s->velocity, g->target, g_get_monotonic_time());
        g->gliding = true;
        fg_wl_request_frames(d);
        return;
    }
    g->follow = FOLLOW_NONE;
    if (follow == FOLLOW_NONE)
        return;
    /* The overview settles open or closed, judged on its absolute openness. */
    FgSwipe whole = *s;
    whole.progress = g->base + s->progress;
    bool open = cancelled ? g->base >= 0.5 : fg_swipe_target(&whole, 0, 1) == 1;
    if (follow == FOLLOW_OVERVIEW)
        fg_wl_overview_follow_end(d, open, s->velocity);
    else if (follow == FOLLOW_LIBRARY && open)
        fg_toggle_overview();
    else if (follow == FOLLOW_OVERVIEW_STEP && open != (g->base >= 0.5)) {
        if (open && !d->overview)
            fg_wl_overview_toggle(d);
        else if (!open && d->overview)
            fg_wl_overview_close(d, NULL);
    }
}

/* ---- libinput events, and passing on the ones that are not ours ---- */

static void swipe_begin(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, swipe_begin);
    struct wlr_pointer_swipe_begin_event *e = data;
    struct Desktop *d = g->desktop;
    g->claimed = d->locked || d->overview || fg_swipe_claims(fg_gesture_fingers_setting(), e->fingers);
    if (!g->claimed) {
        wlr_pointer_gestures_v1_send_swipe_begin(g->protocol, d->seat, e->time_msec, e->fingers);
        return;
    }
    begin(g, e->fingers, usec(e->time_msec));
}

static void swipe_update(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, swipe_update);
    struct wlr_pointer_swipe_update_event *e = data;
    if (!g->claimed) {
        wlr_pointer_gestures_v1_send_swipe_update(g->protocol, g->desktop->seat, e->time_msec, e->dx, e->dy);
        return;
    }
    update(g, e->dx, e->dy, usec(e->time_msec));
}

static void swipe_end(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, swipe_end);
    struct wlr_pointer_swipe_end_event *e = data;
    if (!g->claimed) {
        wlr_pointer_gestures_v1_send_swipe_end(g->protocol, g->desktop->seat, e->time_msec, e->cancelled);
        return;
    }
    g->claimed = false;
    end(g, e->cancelled, usec(e->time_msec));
}

static bool to_app(struct Gestures *g) {
    return !g->desktop->locked && !g->desktop->overview;
}

static void pinch_begin(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, pinch_begin);
    struct wlr_pointer_pinch_begin_event *e = data;
    if (to_app(g))
        wlr_pointer_gestures_v1_send_pinch_begin(g->protocol, g->desktop->seat, e->time_msec, e->fingers);
}

static void pinch_update(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, pinch_update);
    struct wlr_pointer_pinch_update_event *e = data;
    if (to_app(g))
        wlr_pointer_gestures_v1_send_pinch_update(g->protocol, g->desktop->seat, e->time_msec, e->dx, e->dy,
                                                  e->scale, e->rotation);
}

static void pinch_end(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, pinch_end);
    struct wlr_pointer_pinch_end_event *e = data;
    wlr_pointer_gestures_v1_send_pinch_end(g->protocol, g->desktop->seat, e->time_msec, e->cancelled);
}

static void hold_begin(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, hold_begin);
    struct wlr_pointer_hold_begin_event *e = data;
    if (to_app(g))
        wlr_pointer_gestures_v1_send_hold_begin(g->protocol, g->desktop->seat, e->time_msec, e->fingers);
}

static void hold_end(struct wl_listener *listener, void *data) {
    struct Gestures *g = wl_container_of(listener, g, hold_end);
    struct wlr_pointer_hold_end_event *e = data;
    wlr_pointer_gestures_v1_send_hold_end(g->protocol, g->desktop->seat, e->time_msec, e->cancelled);
}

/* ---- Trackpad and mouse preferences ---- */

typedef struct {
    bool tap, tap_drag, natural, typing;
    double speed;
    bool mouse_natural;
    double mouse_speed;
} Pointing;

static GSettings *open_schema(const char *id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

static bool read_pointing(Pointing *p) {
    static GSettings *touchpad, *mouse;
    static bool tried;
    if (!tried) {
        tried = true;
        touchpad = open_schema("org.gnome.desktop.peripherals.touchpad");
        mouse = open_schema("org.gnome.desktop.peripherals.mouse");
    }
    if (!touchpad || !mouse)
        return false;
    *p = (Pointing){
        .tap = g_settings_get_boolean(touchpad, "tap-to-click"),
        .tap_drag = g_settings_get_boolean(touchpad, "tap-and-drag"),
        .natural = g_settings_get_boolean(touchpad, "natural-scroll"),
        .typing = g_settings_get_boolean(touchpad, "disable-while-typing"),
        .speed = g_settings_get_double(touchpad, "speed"),
        .mouse_natural = g_settings_get_boolean(mouse, "natural-scroll"),
        .mouse_speed = g_settings_get_double(mouse, "speed"),
    };
    return true;
}

static void configure(struct wlr_input_device *device, const Pointing *p) {
#if WLR_HAS_LIBINPUT_BACKEND
    if (!wlr_input_device_is_libinput(device))
        return;
    struct libinput_device *li = wlr_libinput_get_device_handle(device);
    if (!li)
        return;
    bool trackpad = libinput_device_config_tap_get_finger_count(li) > 0;
    if (trackpad) {
        libinput_device_config_tap_set_enabled(li, p->tap ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
        libinput_device_config_tap_set_drag_enabled(li, p->tap_drag ? LIBINPUT_CONFIG_DRAG_ENABLED
                                                                    : LIBINPUT_CONFIG_DRAG_DISABLED);
        if (libinput_device_config_dwt_is_available(li))
            libinput_device_config_dwt_set_enabled(li, p->typing ? LIBINPUT_CONFIG_DWT_ENABLED
                                                                 : LIBINPUT_CONFIG_DWT_DISABLED);
    }
    if (libinput_device_config_scroll_has_natural_scroll(li))
        libinput_device_config_scroll_set_natural_scroll_enabled(li, trackpad ? p->natural : p->mouse_natural);
    if (libinput_device_config_accel_is_available(li))
        libinput_device_config_accel_set_speed(li, CLAMP(trackpad ? p->speed : p->mouse_speed, -1., 1.));
#else
    (void)device;
    (void)p;
#endif
}

static void configure_all(struct Gestures *g, bool force) {
    Pointing p;
    if (!read_pointing(&p))
        return;
    char now[sizeof(g->applied)];
    snprintf(now, sizeof(now), "%d%d%d%d%.3f%d%.3f", p.tap, p.tap_drag, p.natural, p.typing, p.speed,
             p.mouse_natural, p.mouse_speed);
    if (!force && strcmp(now, g->applied) == 0)
        return;
    memcpy(g->applied, now, sizeof(now));
    struct Device *dev;
    wl_list_for_each(dev, &g->devices, link) configure(dev->device, &p);
}

static int poll_preferences(void *data) {
    struct Gestures *g = data;
    configure_all(g, false);
    fg_wl_decor_recolor(); /* this loop does not run GLib's, so settings are polled here */
    wl_event_source_timer_update(g->poll, 1000);
    return 0;
}

static void device_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Device *dev = wl_container_of(listener, dev, destroy);
    wl_list_remove(&dev->link);
    wl_list_remove(&dev->destroy.link);
    free(dev);
}

void fg_wl_gestures_add_pointer(struct Desktop *d, struct wlr_input_device *device) {
    struct Gestures *g = d->gestures;
    if (!g)
        return;
    struct Device *dev = calloc(1, sizeof(*dev));
    if (!dev)
        return;
    dev->device = device;
    wl_list_insert(&g->devices, &dev->link);
    watch(&device->events.destroy, &dev->destroy, device_destroy);
    Pointing p;
    if (read_pointing(&p))
        configure(device, &p);
}

/* ---- The lab's FIFO ---- */

static void test_command(struct Gestures *g, const char *line) {
    int64_t now = g_get_monotonic_time();
    unsigned fingers;
    double dx, dy;
    if (sscanf(line, "begin %u", &fingers) == 1) {
        struct wlr_pointer_swipe_begin_event e = {.time_msec = (uint32_t)(now / 1000), .fingers = fingers};
        swipe_begin(&g->swipe_begin, &e);
    } else if (sscanf(line, "update %lf %lf", &dx, &dy) == 2) {
        struct wlr_pointer_swipe_update_event e = {.time_msec = (uint32_t)(now / 1000), .dx = dx, .dy = dy};
        swipe_update(&g->swipe_update, &e);
    } else if (sscanf(line, "warp %lf %lf", &dx, &dy) == 2) {
        fg_wl_test_pointer(g->desktop, dx, dy);
    } else if (strncmp(line, "press", 5) == 0 || strncmp(line, "release", 7) == 0) {
        fg_wl_test_button(g->desktop, line[0] == 'p');
    } else if (strncmp(line, "key ", 4) == 0) {
        char name[64], state[8] = "tap";
        if (sscanf(line + 4, "%63s %7s", name, state) >= 1) {
            if (strcmp(state, "up") != 0) fg_wl_test_key(g->desktop, name, true);
            if (strcmp(state, "down") != 0) fg_wl_test_key(g->desktop, name, false);
        }
    } else if (strcmp(line, "lose-renderer") == 0) {
        fg_wl_renderer_lost(g->desktop);
    } else if (strncmp(line, "end", 3) == 0 || strncmp(line, "cancel", 6) == 0) {
        struct wlr_pointer_swipe_end_event e = {.time_msec = (uint32_t)(now / 1000), .cancelled = line[0] == 'c'};
        swipe_end(&g->swipe_end, &e);
    }
}

static int test_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct Gestures *g = data;
    char buffer[512];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (buffer[i] != '\n') {
                g_string_append_c(g->test_line, buffer[i]);
                continue;
            }
            test_command(g, g->test_line->str);
            g_string_truncate(g->test_line, 0);
        }
    }
    return 0;
}

static void test_open(struct Gestures *g) {
    const char *path = getenv("STILLO_TEST_GESTURES");
    g->test_fd = -1;
    if (!path || !*path)
        return;
    /* Read and write, so the FIFO never reports end of file when a writer closes. */
    g->test_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (g->test_fd < 0) {
        wlr_log(WLR_ERROR, "Stillo gestures: cannot open %s: %s", path, strerror(errno));
        return;
    }
    g->test_line = g_string_new(NULL);
    g->test_source = wl_event_loop_add_fd(wl_display_get_event_loop(g->desktop->display), g->test_fd,
                                          WL_EVENT_READABLE, test_readable, g);
    wlr_log(WLR_INFO, "Stillo gestures: reading test swipes from %s", path);
}

/* ---- Setup ---- */

void fg_wl_gestures_init(struct Desktop *d) {
    struct Gestures *g = calloc(1, sizeof(*g));
    if (!g)
        return;
    g->desktop = d;
    g->protocol = wlr_pointer_gestures_v1_create(d->display);
    wl_list_init(&g->devices);
    d->gestures = g;
    watch(&d->cursor->events.swipe_begin, &g->swipe_begin, swipe_begin);
    watch(&d->cursor->events.swipe_update, &g->swipe_update, swipe_update);
    watch(&d->cursor->events.swipe_end, &g->swipe_end, swipe_end);
    watch(&d->cursor->events.pinch_begin, &g->pinch_begin, pinch_begin);
    watch(&d->cursor->events.pinch_update, &g->pinch_update, pinch_update);
    watch(&d->cursor->events.pinch_end, &g->pinch_end, pinch_end);
    watch(&d->cursor->events.hold_begin, &g->hold_begin, hold_begin);
    watch(&d->cursor->events.hold_end, &g->hold_end, hold_end);
    g->poll = wl_event_loop_add_timer(wl_display_get_event_loop(d->display), poll_preferences, g);
    if (g->poll)
        wl_event_source_timer_update(g->poll, 1000);
    test_open(g);
}

void fg_wl_gestures_finish(struct Desktop *d) {
    struct Gestures *g = d->gestures;
    if (!g)
        return;
    struct wl_listener *listeners[] = {&g->swipe_begin, &g->swipe_update, &g->swipe_end, &g->pinch_begin,
                                       &g->pinch_update, &g->pinch_end, &g->hold_begin, &g->hold_end};
    for (size_t i = 0; i < G_N_ELEMENTS(listeners); ++i)
        wl_list_remove(&listeners[i]->link);
    struct Device *dev, *next;
    wl_list_for_each_safe(dev, next, &g->devices, link) device_destroy(&dev->destroy, NULL);
    if (g->poll)
        wl_event_source_remove(g->poll);
    if (g->test_source)
        wl_event_source_remove(g->test_source);
    if (g->test_fd >= 0)
        close(g->test_fd);
    if (g->test_line)
        g_string_free(g->test_line, TRUE);
    d->gestures = NULL;
    free(g);
}
