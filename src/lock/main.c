/* stillo-lock: lock the session until the user's password is entered.
 *
 * The process started by the desktop is a small supervisor. It takes a per-display lock file so that only
 * one locker runs, sets logind's LockedHint, and on Xorg maps a plain cover window over every screen and
 * pauses pop-up notifications. Then it runs the locker UI (`stillo-lock --ui`) in a child process and waits.
 * Only the child's clean exit after a password check ends the lock. If the child crashes or is killed, the
 * session stays covered (by the cover window on Xorg, by the compositor on Wayland) and a new child starts;
 * after repeated crashes the supervisor runs swaylock or i3lock instead. */
#include "lock.h"
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xcb/dpms.h>
#include <xcb/xcb.h>

#define DUNST "org.freedesktop.Notifications"
#define DUNST_PATH "/org/freedesktop/Notifications"
#define DUNST_CMD "org.dunstproject.cmd0"

static bool wayland_session(void) {
    const char *display = g_getenv("WAYLAND_DISPLAY");
    return display && *display;
}

/* ---- the UI process ---- */

static int run_ui(void) {
    /* The PAM helper is forked before GLib starts any thread. */
    if (!fg_auth_spawn()) {
        fprintf(stderr, "stillo-lock: could not start the password checker\n");
        return 1;
    }
    fg_ui_init();
    return wayland_session() ? fg_wayland_run() : fg_x11_run();
}

/* ---- the supervisor ---- */

static xcb_connection_t *x;
static xcb_window_t cover;

/* A window over every screen in the lock's background colour. It outlives a crashed locker UI. */
static void map_cover(void) {
    x = xcb_connect(NULL, NULL);
    if (!x || xcb_connection_has_error(x)) {
        x = NULL;
        return;
    }
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(x)).data;
    cover = xcb_generate_id(x);
    uint32_t values[] = {0x152329, 1};
    xcb_create_window(x, XCB_COPY_FROM_PARENT, cover, screen->root, 0, 0, screen->width_in_pixels,
                      screen->height_in_pixels, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, values);
    xcb_map_window(x, cover);
    uint32_t above[] = {XCB_STACK_MODE_ABOVE};
    xcb_configure_window(x, cover, XCB_CONFIG_WINDOW_STACK_MODE, above);
    xcb_flush(x);
}

/* ---- displays off while locked, on Xorg ----
 * The X server turns the displays off itself (DPMS) and back on at the first key or movement. The
 * session's own timings come back at unlock. The Wayland compositor does the same in src/wayland/lock.c. */

static struct {
    bool saved, dpms_enabled;
    uint16_t standby, suspend, off;
    int16_t saver_timeout, saver_interval;
    uint8_t saver_blanking, saver_exposures;
} power;

static int display_off_after(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "lock-display-off")) return 0;
    g_autoptr(GSettings) settings = g_settings_new_full(schema, NULL, NULL);
    return CLAMP(g_settings_get_int(settings, "lock-display-off"), 0, 7200);
}

/* Asking a server without the DPMS extension would close the connection, cover and grabs included. */
static bool dpms_capable(void) {
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x, &xcb_dpms_id);
    if (!ext || !ext->present) return false;
    xcb_dpms_capable_reply_t *capable = xcb_dpms_capable_reply(x, xcb_dpms_capable(x), NULL);
    bool yes = capable && capable->capable;
    free(capable);
    return yes;
}

static void lock_power(void) {
    int after = display_off_after();
    xcb_get_screen_saver_reply_t *saver = xcb_get_screen_saver_reply(x, xcb_get_screen_saver(x), NULL);
    if (!saver) return;
    power.saver_timeout = (int16_t)saver->timeout;
    power.saver_interval = (int16_t)saver->interval;
    power.saver_blanking = saver->prefer_blanking;
    power.saver_exposures = saver->allow_exposures;
    free(saver);
    bool dpms = dpms_capable();
    if (dpms) {
        xcb_dpms_info_reply_t *info = xcb_dpms_info_reply(x, xcb_dpms_info(x), NULL);
        xcb_dpms_get_timeouts_reply_t *t = xcb_dpms_get_timeouts_reply(x, xcb_dpms_get_timeouts(x), NULL);
        if (!info || !t) dpms = false;
        else {
            power.dpms_enabled = info->state;
            power.standby = t->standby_timeout;
            power.suspend = t->suspend_timeout;
            power.off = t->off_timeout;
        }
        free(info);
        free(t);
    }
    power.saved = true;
    /* The screen saver would blank (not power off) on its own schedule: the lock screen's setting decides. */
    xcb_set_screen_saver(x, 0, power.saver_interval, power.saver_blanking, power.saver_exposures);
    if (dpms) {
        if (after > 0) {
            xcb_dpms_set_timeouts(x, 0, 0, (uint16_t)after);
            xcb_dpms_enable(x);
        } else {
            xcb_dpms_disable(x);
        }
    } else {
        power.dpms_enabled = false;
        power.off = 0;
        power.standby = power.suspend = 0;
    }
    xcb_flush(x);
}

static void unlock_power(void) {
    if (!power.saved || !x) return;
    xcb_set_screen_saver(x, power.saver_timeout, power.saver_interval, power.saver_blanking, power.saver_exposures);
    if (dpms_capable()) {
        xcb_dpms_set_timeouts(x, power.standby, power.suspend, power.off);
        /* Unlocking needs input, so the displays are on; make sure of it anyway (DPMS must be on for that). */
        xcb_dpms_enable(x);
        xcb_dpms_force_level(x, XCB_DPMS_DPMS_MODE_ON);
        if (!power.dpms_enabled) xcb_dpms_disable(x);
    }
    xcb_flush(x);
}

/* While no locker UI runs, the cover takes the keyboard and pointer so that typing reaches no app. */
static void hold_input(bool hold) {
    if (!x) return;
    if (!hold) {
        xcb_ungrab_keyboard(x, XCB_CURRENT_TIME);
        xcb_ungrab_pointer(x, XCB_CURRENT_TIME);
        xcb_flush(x);
        return;
    }
    uint32_t above[] = {XCB_STACK_MODE_ABOVE};
    xcb_configure_window(x, cover, XCB_CONFIG_WINDOW_STACK_MODE, above);
    xcb_set_input_focus(x, XCB_INPUT_FOCUS_POINTER_ROOT, cover, XCB_CURRENT_TIME);
    free(xcb_grab_keyboard_reply(x, xcb_grab_keyboard(x, 0, cover, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC,
                                                      XCB_GRAB_MODE_ASYNC), NULL));
    free(xcb_grab_pointer_reply(x, xcb_grab_pointer(x, 0, cover, 0, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                                                    XCB_NONE, XCB_NONE, XCB_CURRENT_TIME), NULL));
    xcb_flush(x);
}

static GDBusConnection *session_bus(void) {
    static GDBusConnection *bus;
    if (!bus) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    return bus;
}

static int dunst_paused(void) {
    if (!session_bus()) return -1;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(session_bus(), DUNST, DUNST_PATH,
        "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", DUNST_CMD, "paused"), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, NULL);
    if (!reply) return -1;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    return g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) ? g_variant_get_boolean(value) : -1;
}

static void dunst_pause(bool paused) {
    if (!session_bus()) return;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(session_bus(), DUNST, DUNST_PATH,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", DUNST_CMD, "paused", g_variant_new_boolean(paused)), NULL,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, NULL);
}

/* logind's LockedHint tells other programs, such as `loginctl`, that the session is locked. */
static void locked_hint(bool locked) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) return;
    g_autoptr(GVariant) session = g_dbus_connection_call_sync(bus, "org.freedesktop.login1",
        "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "GetSessionByPID",
        g_variant_new("(u)", (guint32)getpid()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    if (!session) return;
    const char *path;
    g_variant_get(session, "(&o)", &path);
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.login1", path,
        "org.freedesktop.login1.Session", "SetLockedHint", g_variant_new("(b)", locked), NULL,
        G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
}

static bool single_instance(void) {
    const char *runtime = g_get_user_runtime_dir();
    const char *display = wayland_session() ? g_getenv("WAYLAND_DISPLAY") : g_getenv("DISPLAY");
    g_autofree char *safe = g_strdup(display ? display : "default");
    g_strdelimit(safe, "/", '_');
    g_autofree char *path = g_strdup_printf("%s/stillo-lock-%s.lock", runtime, safe);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return true; /* locking without the guard is better than not locking */
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true; /* held until this process exits */
    close(fd);
    return false;
}

static pid_t start(const char *file, char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        execvp(file, argv);
        _exit(127);
    }
    return pid;
}

static int wait_for(pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}

/* swaylock or i3lock, started when our own UI keeps failing. Returns true once one unlocked. */
static bool fallback(void) {
    char *wayland[] = {"swaylock", "-c", "152329", NULL};
    char *xorg[] = {"i3lock", "-n", "-c", "152329", NULL};
    hold_input(false);
    char **argv = wayland_session() ? wayland : xorg;
    pid_t pid = start(argv[0], argv);
    int status = pid > 0 ? wait_for(pid) : -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static gint64 now_ms(void) {
    return g_get_monotonic_time() / 1000;
}

static int supervise(void) {
    if (!single_instance()) return 0; /* already locked */
    signal(SIGPIPE, SIG_IGN);
    bool xorg = !wayland_session();
    int was_paused = -1;
    if (xorg) {
        map_cover();
        if (!x) {
            fprintf(stderr, "stillo-lock: cannot open the X display\n");
            return 1;
        }
        g_autofree char *id = g_strdup_printf("%u", cover);
        g_setenv("STILLO_LOCK_COVER", id, TRUE);
        /* Pop-ups on Xorg are ordinary windows that could show above the lock: hold them until unlock. */
        lock_power();
        was_paused = dunst_paused();
        if (was_paused == 0) dunst_pause(true);
    }
    locked_hint(true);

    /* /proc/self/exe is this very program even when an upgrade has replaced the file meanwhile. */
    char *argv[] = {"stillo-lock", "--ui", NULL};
    gint64 crashes[5] = {0};
    int crash_count = 0, result = 1;
    for (;;) {
        hold_input(false);
        pid_t pid = start("/proc/self/exe", argv);
        int status = pid > 0 ? wait_for(pid) : -1;
        if (WIFEXITED(status) && WEXITSTATUS(status) == FG_LOCK_UNLOCKED) {
            result = 0;
            break;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == FG_LOCK_CANNOT) {
            /* No display, or the compositor refused: another locker holds the session. */
            result = 1;
            break;
        }
        hold_input(true);
        if (WIFSIGNALED(status))
            fprintf(stderr, "stillo-lock: the locker stopped on signal %d; starting it again\n", WTERMSIG(status));
        else
            fprintf(stderr, "stillo-lock: the locker exited with %d; starting it again\n",
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        crashes[crash_count++ % 5] = now_ms();
        bool storm = crash_count >= 5 && now_ms() - crashes[crash_count % 5] < 10000;
        if (storm) {
            fprintf(stderr, "stillo-lock: the locker keeps failing; using the fallback locker\n");
            if (fallback()) {
                result = 0;
                break;
            }
            hold_input(true);
            g_usleep(2 * G_USEC_PER_SEC);
        } else {
            g_usleep(200 * 1000);
        }
    }
    hold_input(false);
    if (xorg) unlock_power();
    if (xorg && was_paused == 0) dunst_pause(false);
    locked_hint(false);
    if (x) {
        xcb_destroy_window(x, cover);
        xcb_flush(x);
        xcb_disconnect(x);
    }
    return result;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--ui") == 0) return run_ui();
    if (argc > 1) {
        fprintf(stderr, "Usage: stillo-lock\nLocks the session until your password is entered.\n");
        return 2;
    }
    return supervise();
}
