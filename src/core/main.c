#define _POSIX_C_SOURCE 200809L
#include "stillo.h"
#include "gesture.h"
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

static pid_t shell_pid;

bool fg_motion_enabled(void) {
    static GSettings *interface;
    if (!interface)
        interface = g_settings_new("org.gnome.desktop.interface");
    return g_settings_get_boolean(interface, "enable-animations");
}

/* A blocked signal mask survives exec, so children start with a clean one: whoever started the session may
 * have left signals blocked (the Wayland loop itself no longer blocks SIGTERM and SIGINT, see server.c). */
static void unblock_signals(void) {
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
}

static void spawned_child(gpointer data) {
    (void)data;
    unblock_signals();
}

static void stop_with_session(gpointer parent) {
    unblock_signals();
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != GPOINTER_TO_INT(parent))
        _exit(1);
}

static void start_auth_agent(void) {
    const char *agents[] = {
        "/usr/lib/policykit-1-gnome/polkit-gnome-authentication-agent-1",
        "/usr/lib/polkit-gnome/polkit-gnome-authentication-agent-1",
        "/usr/bin/lxpolkit",
    };
    for (guint i = 0; i < G_N_ELEMENTS(agents); i++) {
        if (access(agents[i], X_OK) != 0) continue;
        g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
        g_subprocess_launcher_set_child_setup(launcher, stop_with_session, GINT_TO_POINTER(getpid()), NULL);
        g_autoptr(GError) error = NULL;
        g_autoptr(GSubprocess) agent = g_subprocess_launcher_spawn(launcher, &error, agents[i], NULL);
        if (!agent) g_warning("Could not start the authorization agent: %s", error->message);
        return;
    }
}

static void stop_shell(void) {
    if (shell_pid > 0 && waitpid(shell_pid, NULL, WNOHANG) == 0)
        kill(shell_pid, SIGTERM);
}

static void keeper_say(const char *text, int value) {
    char line[160];
    int n = snprintf(line, sizeof line, "Stillo shell keeper: %s %d\n", text, value);
    if (n > 0 && write(STDERR_FILENO, line, (size_t)MIN(n, (int)sizeof line - 1)) < 0)
        return;
}

static void keeper_quit(int sig) {
    (void)sig;
    _exit(0); /* the shell follows through its own parent-death signal */
}

/* SIGUSR1 asks the keeper for a fresh shell (the compositor does after a GPU reset, which leaves the bar,
 * dock and wallpaper without a picture until they are drawn again). */
static volatile sig_atomic_t keeper_shell, keeper_restart_asked;

static void keeper_restart(int sig) {
    (void)sig;
    keeper_restart_asked = 1;
    if (keeper_shell > 0)
        kill((pid_t)keeper_shell, SIGTERM);
}

void fg_restart_shell(void) {
    if (shell_pid > 0)
        kill(shell_pid, SIGUSR1);
}

static pid_t spawn_shell(pid_t keeper) {
    pid_t pid = fork();
    if (pid == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != keeper)
            _exit(1);
        signal(SIGTERM, SIG_DFL);
        execlp("stillo-shell", "stillo-shell", (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* The shell keeper is a tiny process between the session and stillo-shell. Windows belong to the window
 * manager or compositor, so a crashed shell only takes the panel, dock, launcher and plugins with it; the
 * keeper starts it again with a growing pause, and gives up when it keeps failing right after start. */
static _Noreturn void keep_shell(pid_t session) {
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != session)
        _exit(1);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL); /* the Wayland loop blocks SIGTERM for its signalfd */
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, keeper_quit);
    struct sigaction restart = {.sa_handler = keeper_restart, .sa_flags = SA_RESTART};
    sigemptyset(&restart.sa_mask);
    sigaction(SIGUSR1, &restart, NULL);
    for (int fd = 3; fd < 1024; ++fd)
        close(fd);
    pid_t self = getpid();
    unsigned quick_failures = 0;
    long pause_ms = 250;
    for (;;) {
        struct timespec started, ended;
        clock_gettime(CLOCK_MONOTONIC, &started);
        pid_t shell = spawn_shell(self);
        if (shell < 0)
            _exit(1);
        keeper_shell = shell;
        int status = 0;
        while (waitpid(shell, &status, 0) < 0) {
            if (errno != EINTR)
                _exit(1);
        }
        keeper_shell = 0;
        if (keeper_restart_asked) {
            keeper_restart_asked = 0;
            keeper_say("starting a fresh shell as asked, last status", status);
            continue;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            _exit(0); /* a clean exit is deliberate, such as signing out */
        clock_gettime(CLOCK_MONOTONIC, &ended);
        long lived = (long)(ended.tv_sec - started.tv_sec);
        if (lived >= 30) {
            quick_failures = 0;
            pause_ms = 250;
        } else if (++quick_failures > 5) {
            keeper_say("giving up after repeated failures, last status", status);
            _exit(1);
        }
        keeper_say(WIFSIGNALED(status) ? "shell ended by signal" : "shell exited with status",
                   WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
        struct timespec pause = {pause_ms / 1000, (pause_ms % 1000) * 1000000};
        while (nanosleep(&pause, &pause) < 0 && errno == EINTR) {
        }
        pause_ms = MIN(pause_ms * 2, 8000);
    }
}

/* Settings > Network > Proxy writes GNOME's proxy keys. Outside GNOME, GIO, libproxy, curl and most
 * command-line tools read only the usual environment, so a manual proxy becomes that environment for
 * everything the session starts. An automatic (PAC) proxy has no such form; apps that read the keys
 * themselves, such as Firefox, follow it. */
static const char *const proxy_variables[] = {"http_proxy", "https_proxy", "ftp_proxy", "all_proxy", "no_proxy",
                                              "HTTP_PROXY", "HTTPS_PROXY", "FTP_PROXY", "ALL_PROXY", "NO_PROXY"};

static void set_proxy(const char *lower, const char *upper, const char *scheme, GSettings *proxy, const char *child) {
    g_autoptr(GSettings) server = g_settings_get_child(proxy, child);
    g_autofree char *host = g_settings_get_string(server, "host");
    int port = g_settings_get_int(server, "port");
    if (!host || !*host)
        return;
    g_autofree char *url = port > 0 ? g_strdup_printf("%s://%s:%d/", scheme, host, port)
                                    : g_strdup_printf("%s://%s/", scheme, host);
    g_setenv(lower, url, TRUE);
    g_setenv(upper, url, TRUE);
}

static void export_proxy(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.system.proxy", TRUE) : NULL;
    if (!schema)
        return;
    g_autoptr(GSettings) proxy = g_settings_new("org.gnome.system.proxy");
    if (g_settings_get_enum(proxy, "mode") != 1) /* 1 is manual */
        return;
    for (size_t i = 0; i < G_N_ELEMENTS(proxy_variables); i++)
        g_unsetenv(proxy_variables[i]);
    set_proxy("http_proxy", "HTTP_PROXY", "http", proxy, "http");
    set_proxy("https_proxy", "HTTPS_PROXY", "http", proxy, "https");
    set_proxy("ftp_proxy", "FTP_PROXY", "http", proxy, "ftp");
    set_proxy("all_proxy", "ALL_PROXY", "socks5", proxy, "socks");
    g_auto(GStrv) ignore = g_settings_get_strv(proxy, "ignore-hosts");
    g_autofree char *skip = g_strjoinv(",", ignore);
    if (skip && *skip) {
        g_setenv("no_proxy", skip, TRUE);
        g_setenv("NO_PROXY", skip, TRUE);
    }
}


/* GNOME Keyring 46 and later keep SSH keys out of the keyring daemon: gcr-ssh-agent is the agent, and GNOME
 * enables its systemd socket. Stillo uses the same agent when the person has no agent of their own, so ssh
 * and git can use keys unlocked at login. The socket is started for this login only, never enabled. */
static const char *const ssh_agents[] = {"/usr/lib/gcr-ssh-agent", "/usr/libexec/gcr-ssh-agent",
    "/usr/lib/gcr/gcr-ssh-agent", "/usr/libexec/gcr/gcr-ssh-agent"};

static gboolean is_socket(const char *path) {
    GStatBuf st;
    return g_stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static gboolean wait_for_socket(const char *path) {
    for (int i = 0; i < 40 && !is_socket(path); i++)
        g_usleep(25 * 1000);
    return is_socket(path);
}

static void start_ssh_agent(void) {
    if (g_getenv("SSH_AUTH_SOCK") && *g_getenv("SSH_AUTH_SOCK"))
        return; /* the person's own agent (or one from PAM or ~/.profile) wins */
    g_autoptr(GSettings) prefs = g_settings_new("org.stillo.desktop");
    if (!g_settings_get_boolean(prefs, "ssh-agent"))
        return;
    const char *agent = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(ssh_agents) && !agent; i++)
        if (access(ssh_agents[i], X_OK) == 0)
            agent = ssh_agents[i];
    if (!agent)
        return;
    g_autofree char *dir = g_build_filename(g_get_user_runtime_dir(), "gcr", NULL);
    g_autofree char *socket = g_build_filename(dir, "ssh", NULL);
    if (!is_socket(socket)) {
        /* systemd only answers when this runtime directory is the user manager's (not in a private lab). */
        g_autofree char *manager = g_build_filename(g_get_user_runtime_dir(), "systemd", "private", NULL);
        char *start[] = {"systemctl", "--user", "start", "gcr-ssh-agent.socket", NULL};
        gint status = -1;
        if (is_socket(manager))
            g_spawn_sync(NULL, start, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                         G_SPAWN_STDERR_TO_DEV_NULL, spawned_child, NULL, NULL, NULL, &status, NULL);
        if (!is_socket(socket)) {
            /* No systemd user manager: run the agent for the length of this session. */
            g_mkdir_with_parents(dir, 0700);
            g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
            g_subprocess_launcher_set_child_setup(launcher, stop_with_session, GINT_TO_POINTER(getpid()), NULL);
            g_autoptr(GError) error = NULL;
            g_autoptr(GSubprocess) child = g_subprocess_launcher_spawn(launcher, &error, agent, "--base-dir", dir, NULL);
            if (!child) {
                g_warning("Could not start the SSH agent: %s", error->message);
                return;
            }
        }
        if (!wait_for_socket(socket)) {
            g_warning("The SSH agent did not open %s", socket);
            return;
        }
    }
    g_setenv("SSH_AUTH_SOCK", socket, TRUE);
}

void fg_start_shell(void) {
    fg_guard_browser_logins(); /* before the shell, autostart or a link can start a browser */
    /* Two GPUs: Chromium and Electron through Xwayland (gpu-quirk.c). The shell's launcher reads the variable. */
    if (!g_getenv("STILLO_CHROMIUM_X11") && fg_gpu_count("/sys") > 1)
        g_setenv("STILLO_CHROMIUM_X11", "1", TRUE);
    int quirk = fg_apply_chromium_gpu_quirk(g_get_user_config_dir(), g_get_user_state_dir(), "/sys");
    if (quirk)
        g_message("Updated the Xwayland flag for Chromium and Electron in %d flags file(s)", quirk);
    start_ssh_agent();
    GPtrArray *update = g_ptr_array_new();
    const char *const exported[] = {"dbus-update-activation-environment", "--systemd", "DISPLAY", "WAYLAND_DISPLAY",
        "XAUTHORITY", "XDG_CONFIG_DIRS", "DCONF_PROFILE", "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "GTK_CSD",
        "QT_QPA_PLATFORMTHEME"};
    for (size_t i = 0; i < G_N_ELEMENTS(exported); i++)
        g_ptr_array_add(update, (char *)exported[i]);
    for (size_t i = 0; i < G_N_ELEMENTS(proxy_variables); i++)
        if (g_getenv(proxy_variables[i]))
            g_ptr_array_add(update, (char *)proxy_variables[i]);
    if (g_getenv("SSH_AUTH_SOCK"))
        g_ptr_array_add(update, "SSH_AUTH_SOCK");
    g_ptr_array_add(update, NULL);
    GError *error = NULL;
    if (!g_spawn_sync(NULL, (char **)update->pdata, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                      NULL, NULL, NULL, &error)) {
        g_warning("Could not export desktop environment: %s", error->message);
        g_clear_error(&error);
    }
    g_ptr_array_free(update, TRUE);
    pid_t parent = getpid();
    shell_pid = fork();
    if (shell_pid < 0) {
        perror("launch stillo-shell");
        return;
    }
    if (shell_pid == 0)
        keep_shell(parent);
    atexit(stop_shell);
    start_auth_agent();
    char *restore[] = {"stillo-displays", "--watch", NULL};
    g_spawn_async(NULL, restore, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, NULL);
    g_autoptr(GSettings) prefs = g_settings_new("org.stillo.desktop");
    if (!g_settings_get_boolean(prefs, "notification-content")) {
        /* Settings → Notifications → Show message text is off: keep pop-ups to the app name. */
        char *hide[] = {"dunstctl", "rule", "stillo-private", "enable", NULL};
        g_spawn_async(NULL, hide, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, NULL);
    }
}

/* The shell forwards the shortcut to the plugin that declared it. */
void fg_run_plugin_shortcut(const FgBindings *b, int lookup) {
    int i = lookup - FG_ACT_COUNT;
    if (i < 0 || (unsigned)i >= b->plugin_count) return;
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (bus) {
        if (g_dbus_connection_emit_signal(bus, NULL, "/org/stillo/Shell", "org.stillo.Shell", "PluginShortcut",
                                          g_variant_new("(s)", b->plugin_key[i]), &error))
            g_dbus_connection_flush_sync(bus, NULL, &error);
        g_object_unref(bus);
    }
    if (error) {
        g_warning("Could not forward a plugin shortcut: %s", error->message);
        g_error_free(error);
    }
}

void fg_toggle_overview(void) {
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (bus) {
        if (g_dbus_connection_emit_signal(bus, NULL, "/org/stillo/Shell", "org.stillo.Shell",
                                          "ToggleOverview", NULL, &error))
            g_dbus_connection_flush_sync(bus, NULL, &error);
        g_object_unref(bus);
    }
    if (error) {
        g_warning("Could not toggle the shell launcher: %s", error->message);
        g_error_free(error);
    }
}

static GSettings *desktop_settings(void) {
    static GSettings *prefs;
    if (!prefs) prefs = g_settings_new("org.stillo.desktop");
    return prefs;
}

void fg_snap_rules_load(FgSnapRules *rules, unsigned shared) {
    GSettings *prefs = desktop_settings();
    /* snap-region is the master switch: off, top corners only, or every edge and corner. */
    int region = g_settings_get_enum(prefs, "snap-region");
    for (int i = 0; i < FG_HOT_COUNT; ++i) {
        g_autofree char *nick = g_settings_get_string(prefs, fg_hotspot_keys[i]);
        bool active = region == 2 || (region == 1 && (i == FG_HOT_TOP_LEFT || i == FG_HOT_TOP_RIGHT));
        rules->zone[i] = active ? fg_zone_from_nick(nick) : FG_ZONE_NONE;
    }
    rules->distance = g_settings_get_int(prefs, "snap-distance");
    rules->seam = g_settings_get_int(prefs, "snap-seam-distance");
    rules->shared = shared;
}

FgZone fg_drag_zone(FgRect output, unsigned shared, double x, double y) {
    FgSnapRules rules;
    fg_snap_rules_load(&rules, shared);
    return fg_snap_zone(output, x, y, &rules);
}

unsigned fg_workspace_count_setting(void) {
    return (unsigned)g_settings_get_int(desktop_settings(), "workspace-count");
}

/* Adds a desktop from the overview; Settings and the other session see the new count. */
bool fg_workspace_count_store(unsigned count) {
    GSettings *prefs = desktop_settings();
    if (!g_settings_set_int(prefs, "workspace-count", (int)count))
        return false;
    g_settings_sync();
    return true;
}

/* An installed schema older than this build has no gesture keys yet: three fingers, as shipped. */
static int gesture_fingers(const char *key) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop_settings(), "settings-schema", &schema, NULL);
    if (!schema || !g_settings_schema_has_key(schema, key)) return 3;
    int fingers = g_settings_get_int(desktop_settings(), key);
    return fingers == 3 || fingers == 4 ? fingers : 0;
}

FgGestureFingers fg_gesture_fingers_setting(void) {
    return (FgGestureFingers){gesture_fingers("gesture-overview-fingers"), gesture_fingers("gesture-workspace-fingers")};
}

/* The terminal chosen in Settings > Default Apps: the first entry of xdg-terminals.list (the xdg-terminal-exec
 * convention), desktop-specific list first. */
static GDesktopAppInfo *preferred_terminal(void) {
    const char *names[] = {"stillo-xdg-terminals.list", "xdg-terminals.list"};
    for (unsigned n = 0; n < G_N_ELEMENTS(names); n++) {
        g_autofree char *path = g_build_filename(g_get_user_config_dir(), names[n], NULL), *text = NULL;
        if (!g_file_get_contents(path, &text, NULL, NULL))
            continue;
        g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *id = g_strstrip(lines[i]);
            if (*id == '+')
                id++;
            if (!*id || *id == '#' || *id == '-')
                continue;
            GDesktopAppInfo *app = g_desktop_app_info_new(id);
            if (app)
                return app;
        }
    }
    return NULL;
}

void fg_launch_terminal(void) {
    GDesktopAppInfo *chosen = preferred_terminal();
    if (chosen) {
        g_autoptr(GError) failure = NULL;
        gboolean ok = g_desktop_app_info_launch_uris_as_manager(chosen, NULL, NULL, G_SPAWN_SEARCH_PATH,
                                                                spawned_child, NULL, NULL, NULL, &failure);
        g_object_unref(chosen);
        if (ok)
            return;
        g_warning("Could not launch the chosen terminal: %s", failure->message);
    }
    char *args[] = {"stillo-terminal", NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, &error)) {
        g_warning("Could not launch terminal: %s", error->message);
        g_error_free(error);
    }
}

/* stillo-lock keeps a single instance per display, so locking an already locked session does nothing.
 * swaylock and i3lock remain as a fallback when it is not installed. */
void fg_lock_session(void) {
    char *stillo[] = {"stillo-lock", NULL};
    char *x11[] = {"i3lock", "-c", "152329", NULL};
    char *wayland[] = {"swaylock", "-c", "152329", NULL};
    GError *error = NULL;
    if (g_spawn_async(NULL, stillo, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, &error))
        return;
    g_warning("Could not start stillo-lock: %s", error->message);
    g_clear_error(&error);
    char **args = g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0 ? wayland : x11;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, &error)) {
        g_warning("Could not start the screen locker: %s", error->message);
        g_error_free(error);
    }
}

void fg_launch_screenshot(const char *mode) {
    char *args[] = {"stillo-screenshot", (char *)mode, NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_SEARCH_PATH, spawned_child, NULL, NULL, &error)) {
        g_warning("Could not start stillo-screenshot: %s", error->message);
        g_error_free(error);
    }
}

void fg_agent_translate(void) {
    g_autofree char *path = g_find_program_in_path("stillo-agent");
    if (!path) return; /* the optional stillo-agent package is not installed */
    char *args[] = {path, "--translate", NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_DEFAULT, spawned_child, NULL, NULL, &error)) {
        g_warning("Could not start stillo-agent: %s", error->message);
        g_error_free(error);
    }
}

void fg_toggle_agent(void) {
    GSettings *prefs = desktop_settings();
    if (!g_settings_get_boolean(prefs, "agent-double-shift")) return;
    g_autofree char *path = g_find_program_in_path("stillo-agent");
    if (!path) return; /* the optional stillo-agent package is not installed */
    char *args[] = {path, "--toggle", NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_DEFAULT, spawned_child, NULL, NULL, &error)) {
        g_warning("Could not start stillo-agent: %s", error->message);
        g_error_free(error);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--lock") == 0) {
        fg_lock_session();
        return EXIT_SUCCESS;
    }
    if (argc != 3 || strcmp(argv[1], "--backend") != 0 ||
        (strcmp(argv[2], "x11") != 0 && strcmp(argv[2], "wayland") != 0)) {
        fprintf(stderr, "Usage: stillo-core --backend {x11|wayland}\n");
        return EXIT_FAILURE;
    }
    fg_migrate_from_fagran();
    const char *system_config = g_getenv("XDG_CONFIG_DIRS");
    /* Wayland adds its own directory first: it selects the wlroots screen-capture portal, which
     * cannot start on Xorg and would stall every portal request there. */
    bool wayland = strcmp(argv[2], "wayland") == 0;
    /* The shell writes the notification banner config (duration, position, style) into a directory of the
     * person's own; dunst uses the first dunst/dunstrc it finds, so it comes before the system defaults. */
    g_autofree char *banners = g_build_filename(g_get_user_config_dir(), "stillo", "notifications", NULL);
    g_autofree char *config_dirs = g_strconcat(banners, ":", wayland ? STILLO_CONFIG_DIR "-wayland:" : "",
        STILLO_CONFIG_DIR, ":", system_config && *system_config ? system_config : "/etc/xdg", NULL);
    g_setenv("XDG_CONFIG_DIRS", config_dirs, TRUE);
    /* Launchers that fix apps the desktop cannot fix from outside come first in PATH (see
     * data/app-launchers): password managers that hide their memory lose the file chooser portal. */
    const char *launchers = STILLO_LIBDIR "/stillo/app-launchers";
    const char *path = g_getenv("PATH");
    if (g_file_test(launchers, G_FILE_TEST_IS_DIR) && (!path || !strstr(path, launchers))) {
        g_autofree char *with = g_strconcat(launchers, ":", path && *path ? path : "/usr/local/bin:/usr/bin", NULL);
        g_setenv("PATH", with, TRUE);
    }
    g_setenv("DCONF_PROFILE", STILLO_DCONF_PROFILE, TRUE);
    /* "GNOME" second: Chromium, Electron (VS Code, Slack, Signal...) and other apps only use the Secret Service
     * (GNOME Keyring) on desktops they recognise, and otherwise keep passwords in plain text. Budgie and Pantheon
     * do the same. Stillo's own names come first, so stillo-portals.conf and stillo-mimeapps.list still win. */
    g_setenv("XDG_CURRENT_DESKTOP", "Stillo:GNOME", TRUE);
    /* Prefer GTK's own frames. On Wayland a user can opt into xdg-decoration. */
    g_setenv("GTK_CSD", "1", !wayland);
    /* Qt apps use the GTK file dialogs and colours (qt5-gtk-platformtheme), unless the person chose otherwise. */
    g_setenv("QT_QPA_PLATFORMTHEME", "gtk3", FALSE);
    /* With stillo-agent installed, GTK 3 apps get "Translate" in their right-click menu for selected text. */
    if (g_file_test(STILLO_LIBDIR "/gtk-3.0/modules/libstillo-agent-translate.so", G_FILE_TEST_EXISTS)) {
        const char *modules = g_getenv("GTK_MODULES");
        if (!modules || !strstr(modules, "stillo-agent-translate")) {
            g_autofree char *with = modules && *modules ? g_strconcat(modules, ":stillo-agent-translate", NULL)
                                                        : g_strdup("stillo-agent-translate");
            g_setenv("GTK_MODULES", with, TRUE);
        }
    }
    g_setenv("XDG_SESSION_TYPE", argv[2], TRUE);
    export_proxy();
    g_autofree char *core_pid = g_strdup_printf("%d", (int)getpid());
    g_setenv("STILLO_CORE_PID", core_pid, TRUE); /* the shell's session menu ends the session through it */
    fprintf(stderr, "Starting Stillo %s session\n", argv[2]);
    return strcmp(argv[2], "x11") == 0 ? fg_x11_run() : fg_wayland_run();
}
