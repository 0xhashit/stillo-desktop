/* The window menu runs as its own small GTK process, stillo-window-menu, so that neither the Xorg window
 * manager nor the compositor draws menus. It prints the chosen action on one line and exits; Escape or a
 * click elsewhere exits without output. Only one menu is open at a time. */
#define _POSIX_C_SOURCE 200809L
#include "stillo.h"
#include <glib.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static GPid menu_pid;
static int menu_fd = -1;

static void child_setup(gpointer data) {
    (void)data;
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL); /* the Wayland loop blocks SIGTERM for its signalfd */
}

void fg_window_menu_close(void) {
    if (menu_pid > 0) {
        kill(menu_pid, SIGTERM);
        waitpid(menu_pid, NULL, 0);
    }
    menu_pid = 0;
    if (menu_fd >= 0) close(menu_fd);
    menu_fd = -1;
}

int fg_window_menu_open(int x, int y, unsigned flags) {
    fg_window_menu_close();
    char at_x[16], at_y[16];
    g_snprintf(at_x, sizeof at_x, "%d", x);
    g_snprintf(at_y, sizeof at_y, "%d", y);
    char *argv[8] = {"stillo-window-menu", "--x", at_x, "--y", at_y};
    int n = 5;
    if (flags & FG_MENU_IS_PIP) argv[n++] = "--pip";
    if (flags & FG_MENU_IS_MAXIMIZED) argv[n++] = "--maximized";
    argv[n] = NULL;
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async_with_pipes(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD, child_setup,
                                  NULL, &menu_pid, NULL, &menu_fd, NULL, &error)) {
        g_warning("Could not open the window menu: %s", error->message);
        menu_pid = 0;
        menu_fd = -1;
    }
    return menu_fd;
}

FgMenuAction fg_window_menu_read(int fd) {
    if (fd != menu_fd || fd < 0) return FG_MENU_NONE;
    char line[64] = {0};
    ssize_t got = read(fd, line, sizeof line - 1);
    if (got < 0) got = 0;
    line[got] = 0;
    fg_window_menu_close();
    g_strstrip(line);
    if (strcmp(line, "pip") == 0) return FG_MENU_PIP;
    if (strcmp(line, "minimize") == 0) return FG_MENU_MINIMIZE;
    if (strcmp(line, "maximize") == 0) return FG_MENU_MAXIMIZE;
    if (strcmp(line, "close") == 0) return FG_MENU_CLOSE;
    return FG_MENU_NONE;
}
