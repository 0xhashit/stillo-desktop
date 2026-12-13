#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/util/log.h>

static struct wlr_surface *icon_socket(struct Desktop *d, uint32_t xid) {
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {
        struct wlr_xwayland_surface *x = w->x11;
        // wlroots obtains this local client PID from the server's XRes extension.
        if (w->mapped && x && x->override_redirect && x->pid == d->tray_pid &&
            x->window_id == xid && x->width == 24 && x->height == 24 && x->surface && x->surface->mapped)
            return x->surface;
    }
    return NULL;
}

static int tray_input(int fd, uint32_t mask, void *data) {
    struct Desktop *d = data;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        fg_wl_tray_stop(d);
        return 0;
    }
    uint32_t click[2];
    if (recv(fd, click, sizeof(click), MSG_TRUNC) != (ssize_t)sizeof(click) ||
        click[1] < 1 || click[1] > 7 || d->locked || d->overview || d->drag || d->keyboard_panel ||
        d->seat->pointer_state.button_count || wlr_seat_pointer_has_grab(d->seat)) return 0;
    struct wlr_surface *surface = icon_socket(d, click[0]);
    if (!surface) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
    wlr_seat_pointer_notify_enter(d->seat, surface, 12, 12);
    if (d->seat->pointer_state.focused_surface != surface) return 0;
    wlr_seat_pointer_notify_motion(d->seat, time, 12, 12);
    if (click[1] <= 3) {
        const uint32_t buttons[] = {BTN_LEFT, BTN_MIDDLE, BTN_RIGHT};
        wlr_seat_pointer_notify_button(d->seat, time, buttons[click[1] - 1], WL_POINTER_BUTTON_STATE_PRESSED);
        wlr_seat_pointer_notify_button(d->seat, time, buttons[click[1] - 1], WL_POINTER_BUTTON_STATE_RELEASED);
    } else {
        int direction = (click[1] == 4 || click[1] == 6) ? -1 : 1;
        wlr_seat_pointer_notify_axis(d->seat, time, click[1] < 6 ? WL_POINTER_AXIS_VERTICAL_SCROLL :
            WL_POINTER_AXIS_HORIZONTAL_SCROLL, direction * 15, direction * WLR_POINTER_AXIS_DISCRETE_STEP,
            WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
    }
    wlr_seat_pointer_notify_frame(d->seat);
    d->tray_focus = true;
    return 0;
}

void fg_wl_tray_stop(struct Desktop *d) {
    if (!d->tray_source) return;
    wl_event_source_remove(d->tray_source);
    close(d->tray_fd);
    d->tray_source = NULL;
    d->tray_pid = 0;
}

void fg_wl_tray_ready(struct wl_listener *listener, void *unused) {
    (void)unused;
    struct Desktop *d = wl_container_of(listener, d, xwayland_ready);
    fg_wl_tray_stop(d);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) < 0) {
        wlr_log_errno(WLR_ERROR, "Could not open private X11 tray connection");
        return;
    }
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_take_fd(launcher, pair[1], 3);
    g_subprocess_launcher_setenv(launcher, "STILLO_TRAY_INPUT_FD", "3", TRUE);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_launcher_spawn(launcher, &error, "stillo-tray-bridge", NULL);
    if (!child) {
        wlr_log(WLR_ERROR, "Could not start the X11 tray bridge: %s", error->message);
        close(pair[0]);
        return;
    }
    const char *id = g_subprocess_get_identifier(child);
    d->tray_pid = id ? (pid_t)g_ascii_strtoll(id, NULL, 10) : 0;
    d->tray_fd = pair[0];
    if (d->tray_pid > 0) d->tray_source = wl_event_loop_add_fd(wl_display_get_event_loop(d->display),
        pair[0], WL_EVENT_READABLE, tray_input, d);
    if (!d->tray_source) close(pair[0]);
}
