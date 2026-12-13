#define _POSIX_C_SOURCE 200809L
/* stillo-displays: the session's display watcher, the rollback guard behind the Displays page
 * of Stillo Settings, and a listing for tests. Run without arguments it opens that page. */
#include "display.h"
#include "editor.h"
#include <gdk/gdk.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <errno.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* The rollback guard. It outlives the editor: if the editor closes, crashes or the
 * confirmation times out, it restores the layout recorded before the change. It
 * also reverts at once when a display is plugged or unplugged during the countdown,
 * and drops outputs that disappeared so the restored layout stays visible. */
static gboolean revert(char **args) {
    gboolean wayland = g_str_equal(args[0], "wlr-randr");
    if (!wayland)
        display_probe_x11(); /* Notice a connector that went away unannounced. */
    for (int attempt = 0; attempt < 3; ++attempt) {
        g_autoptr(GError) error = NULL;
        DisplayState *now = display_read(wayland, &error);
        if (!now) {
            g_usleep(300 * 1000);
            continue;
        }
        g_auto(GStrv) valid = display_revalidate(args, now);
        display_free(now);
        if (display_run(valid, FALSE, &error))
            return TRUE;
        g_printerr("stillo-displays: rollback attempt failed: %s\n", error->message);
        g_usleep(300 * 1000);
    }
    return FALSE;
}


static int guard(char **args) {
    g_autofree char *path = display_guard_path();
    g_autofree char *pid = g_strdup_printf("%d\n", (int)getpid());
    g_file_set_contents(path, pid, -1, NULL);
    gboolean wayland = g_str_equal(args[0], "wlr-randr");
    DisplayState *initial = display_read(wayland, NULL);
    g_autofree char *connected = initial ? display_connected(initial) : NULL;
    display_free(initial);
    int hotplug = display_hotplug_open();
    struct pollfd fds[2] = {{.fd = STDIN_FILENO, .events = POLLIN}, {.fd = hotplug, .events = POLLIN}};
    gint64 end = g_get_monotonic_time() + 18 * G_TIME_SPAN_SECOND;
    char answer = 0;
    gboolean changed = FALSE;
    while (!changed && g_get_monotonic_time() < end) {
        int wait = (int)MAX(0, (end - g_get_monotonic_time()) / 1000);
        int result = poll(fds, hotplug >= 0 ? 2 : 1, MIN(wait, 1000));
        if (result < 0 && errno == EINTR)
            continue;
        if (result < 0)
            break;
        if (fds[0].revents) {
            if (read(STDIN_FILENO, &answer, 1) != 1)
                answer = 0; /* The editor went away. */
            break;
        }
        gboolean drm = hotplug >= 0 && (fds[1].revents & POLLIN) && display_hotplug_drain(hotplug);
        if (drm && !wayland) {
            g_usleep(200 * 1000);
            display_probe_x11();
        }
        if (!drm && result > 0)
            continue;
        DisplayState *now = display_read(wayland, NULL);
        g_autofree char *seen = now ? display_connected(now) : NULL;
        display_free(now);
        changed = connected && seen && !g_str_equal(connected, seen);
    }
    if (hotplug >= 0)
        close(hotplug);
    int code = GUARD_KEPT;
    if (changed)
        g_printerr("stillo-displays: displays changed during confirmation, reverting\n");
    if (answer != 'K' || changed)
        code = !revert(args) ? GUARD_FAILED : changed ? GUARD_HOTPLUG : GUARD_REVERTED;
    g_unlink(path);
    return code;
}

/* The session watcher: restores the saved arrangement at login and whenever the set
 * of connected displays changes. On Xorg it also turns off outputs that were unplugged
 * while still driven and lights up newly connected ones, since the X server does
 * neither by itself. */
typedef struct {
    gboolean wayland;
    char *connected;
    guint pending;
    Display *x;
    GMainLoop *loop;
} Watch;

static void x11_without_profile(DisplayState *s) {
    int right = 0;
    gboolean any = FALSE;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (!h->enabled)
            continue;
        int w, t;
        display_head_size(h, &w, &t);
        right = MAX(right, h->x + w);
        any = TRUE;
    }
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (h->enabled || h->current >= 0)
            continue;
        /* Connected but never driven: a new display. Extend to the right. */
        for (guint m = 0; m < h->modes->len; ++m)
            if (h->current < 0 || ((DisplayMode *)h->modes->pdata[m])->preferred)
                h->current = (int)m;
        h->enabled = h->current >= 0;
        h->x = right;
        h->y = 0;
        int w, t;
        display_head_size(h, &w, &t);
        right += w;
        any |= h->enabled;
    }
    if (!any) {
        DisplayHead *h = s->heads->pdata[0];
        h->enabled = TRUE;
        h->x = h->y = 0;
    }
}

static gboolean settle(gpointer data) {
    Watch *w = data;
    w->pending = 0;
    if (display_guard_active())
        return G_SOURCE_REMOVE; /* An unconfirmed change owns the layout until it ends. */
    g_autoptr(GError) error = NULL;
    DisplayState *s = display_read(w->wayland, &error);
    if (!s)
        return G_SOURCE_REMOVE;
    g_autofree char *connected = display_connected(s);
    gboolean changed = g_strcmp0(connected, w->connected) != 0;
    if (!changed && !s->stale->len) {
        display_free(s);
        return G_SOURCE_REMOVE;
    }
    g_free(w->connected);
    w->connected = g_steal_pointer(&connected);
    gboolean found = FALSE;
    gboolean ok = display_restore_state(s, &found, &error);
    if (!found && !w->wayland) {
        x11_without_profile(s);
        g_auto(GStrv) command = display_command(s, NULL);
        g_clear_error(&error);
        ok = display_run(command, FALSE, &error);
    }
    if (!ok && error)
        g_printerr("stillo-displays: could not apply the layout: %s\n", error->message);
    g_autofree char *shown = g_strdelimit(g_strdup(w->connected), "\n", ' ');
    g_print("stillo-displays: connected displays are now %s; %s\n", shown,
            found ? "restored the saved arrangement" : "kept a usable arrangement");
    display_free(s);
    return G_SOURCE_REMOVE;
}

static void schedule(Watch *w) {
    if (w->pending)
        g_source_remove(w->pending);
    w->pending = g_timeout_add(800, settle, w);
}

static void watch_monitor(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display;
    (void)monitor;
    schedule(data);
}

static gboolean x11_event(gint fd, GIOCondition condition, gpointer data) {
    (void)fd;
    Watch *w = data;
    if (condition & (G_IO_HUP | G_IO_ERR)) {
        g_main_loop_quit(w->loop);
        return G_SOURCE_REMOVE;
    }
    gboolean relevant = FALSE;
    while (XPending(w->x)) {
        XEvent event;
        XNextEvent(w->x, &event);
        relevant = TRUE;
    }
    if (relevant)
        schedule(w);
    return G_SOURCE_CONTINUE;
}

static gboolean kernel_hotplug(gint fd, GIOCondition condition, gpointer data) {
    (void)condition;
    if (display_hotplug_drain(fd)) {
        if (g_getenv("STILLO_DISPLAYS_DEBUG"))
            g_print("stillo-displays: kernel reported a DRM change\n");
        display_probe_x11(); /* RandR then reports the change to x11_event. */
        schedule(data);
    }
    return G_SOURCE_CONTINUE;
}

static int x11_io_error(Display *dpy) {
    (void)dpy;
    _exit(0); /* The X server went away with the session. */
}

static int watch_session(gboolean wayland) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* The session process may spawn us with its signals blocked; stay stoppable. */
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    display_restore(wayland);
    Watch w = {.wayland = wayland, .loop = g_main_loop_new(NULL, FALSE)};
    DisplayState *s = display_read(wayland, NULL);
    w.connected = s ? display_connected(s) : NULL;
    display_free(s);
    if (wayland) {
        if (!gdk_init_check(NULL, NULL))
            return 1;
        GdkDisplay *display = gdk_display_get_default();
        g_signal_connect(display, "monitor-added", G_CALLBACK(watch_monitor), &w);
        g_signal_connect(display, "monitor-removed", G_CALLBACK(watch_monitor), &w);
        g_signal_connect_swapped(display, "closed", G_CALLBACK(g_main_loop_quit), w.loop);
    } else {
        XSetIOErrorHandler(x11_io_error);
        w.x = XOpenDisplay(NULL);
        if (!w.x)
            return 1;
        int base, error;
        if (!XRRQueryExtension(w.x, &base, &error))
            return 1;
        XRRSelectInput(w.x, DefaultRootWindow(w.x), RROutputChangeNotifyMask | RRScreenChangeNotifyMask);
        XFlush(w.x);
        g_unix_fd_add(ConnectionNumber(w.x), G_IO_IN | G_IO_HUP | G_IO_ERR, x11_event, &w);
        int hotplug = display_hotplug_open();
        if (hotplug >= 0)
            g_unix_fd_add(hotplug, G_IO_IN, kernel_hotplug, &w);
    }
    g_main_loop_run(w.loop);
    g_free(w.connected);
    return 0;
}

/* A machine-readable summary for tests and bug reports. */
static int list(gboolean wayland) {
    g_autoptr(GError) error = NULL;
    DisplayState *s = display_read(wayland, &error);
    if (!s) {
        g_printerr("%s\n", error->message);
        return 1;
    }
    g_autofree char *profile = display_profile_path(s);
    g_autoptr(GArray) sizes = display_common_sizes(s);
    g_print("profile %s%s\nmirrored %s\nmirror-sizes", profile,
            g_file_test(profile, G_FILE_TEST_EXISTS) ? "" : " (none)",
            display_is_mirrored(s) ? "yes" : "no");
    for (guint i = 0; i < sizes->len; ++i)
        g_print(" %dx%d", g_array_index(sizes, DisplaySize, i).width,
                g_array_index(sizes, DisplaySize, i).height);
    g_print("\n");
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        int w, t;
        display_head_size(h, &w, &t);
        g_print("%u %s enabled=%s %dx%d+%d+%d scale=%g rotation=%d preferred=%s key=\"%s\" "
                "description=\"%s\"\n",
                i + 1, h->name, h->enabled ? "yes" : "no", w, t, h->x, h->y, h->scale,
                h->rotation, h->primary ? "yes" : "no", h->key,
                h->description ? h->description : "");
    }
    for (guint i = 0; i < s->stale->len; ++i)
        g_print("stale %s\n", (char *)s->stale->pdata[i]);
    display_free(s);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && g_str_equal(argv[1], "--list"))
        return list(display_wayland_session());
    if (argc == 2 && g_str_equal(argv[1], "--print-command")) {
        DisplayState *s = display_read(display_wayland_session(), NULL);
        if (!s)
            return 1;
        g_auto(GStrv) command = display_command(s, NULL);
        for (guint i = 0; command[i]; ++i) {
            g_autofree char *quoted = g_shell_quote(command[i]);
            g_print("%s%s", i ? " " : "", quoted);
        }
        g_print("\n");
        display_free(s);
        return 0;
    }
    if (argc == 2 && g_str_equal(argv[1], "--restore"))
        return display_restore(display_wayland_session());
    if (argc == 2 && g_str_equal(argv[1], "--watch"))
        return watch_session(display_wayland_session());
    if (argc > 3 && g_str_equal(argv[1], "--guard") &&
        (g_str_equal(argv[2], "wlr-randr") || g_str_equal(argv[2], "xrandr")))
        return guard(argv + 2);
    if (argc > 1) {
        g_printerr("Usage: stillo-displays [--list | --print-command | --restore | --watch]\n");
        return 2;
    }
    /* The editor lives in Stillo Settings. */
    execlp("stillo-settings", "stillo-settings", "--page", "displays", (char *)NULL);
    g_printerr("stillo-displays: cannot start stillo-settings: %s\n", g_strerror(errno));
    return 1;
}
