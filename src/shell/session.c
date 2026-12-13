// The session menu in the top bar: lock, log out, restart, restart and restore, power off. Before the
// session ends in any way the shell freezes the saved snapshot (see src/core/session.h), so apps that close
// during logout or shutdown are not recorded as closed. Shutdowns started elsewhere freeze it too, through
// logind's PrepareForShutdown signal.
#define _POSIX_C_SOURCE 200809L
#include "shell.h"
#include <gdk/gdkwayland.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gunixfdlist.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum { ACTION_LOG_OUT, ACTION_RESTART, ACTION_RESTORE, ACTION_POWER_OFF } Action;

typedef struct {
    const char *name;    /* accessible name of the menu item */
    const char *label;   /* menu item label */
    const char *title;   /* confirmation question */
    const char *detail;  /* what happens, and that unsaved work is lost */
    const char *confirm; /* confirming button */
    const char *icon;    /* shown at the top of the alert */
} ActionText;

static const ActionText texts[] = {
    [ACTION_LOG_OUT] = {"Log out", "_Log Out…", "Log out now?",
                        "Open apps will close. Save your work first.", "_Log Out", "system-log-out"},
    [ACTION_RESTART] = {"Restart", "_Restart…", "Restart now?",
                        "Open apps will close. Save your work first.", "_Restart", "system-reboot"},
    [ACTION_RESTORE] = {"Restart and restore apps", "Restart and Res_tore…", "Restart and restore apps?",
                        "Your open apps will come back where they are now. Save your work first.",
                        "_Restart", "system-reboot"},
    [ACTION_POWER_OFF] = {"Power off", "_Power Off…", "Power off now?",
                          "Open apps will close. Save your work first.", "_Power Off", "system-shutdown"},
};

static GDBusConnection *system_bus;
static int shutdown_lock = -1;
static gboolean asking;

static char *freeze_path(void) {
    return g_build_filename(g_get_user_runtime_dir(), "stillo-session-frozen", NULL);
}

static char *restore_path(void) {
    return g_build_filename(g_get_user_state_dir(), "stillo", "restore-next", NULL);
}

static gboolean touch(const char *path, GError **error) {
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        int code = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "Could not create %s: %s", path,
                    g_strerror(code));
        return FALSE;
    }
    close(fd);
    return TRUE;
}

static gboolean freeze(GError **error) {
    g_autofree char *path = freeze_path();
    return touch(path, error);
}

static void thaw(void) {
    g_autofree char *path = freeze_path();
    unlink(path);
}

static gboolean mark_restore(GError **error) {
    g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "stillo", NULL);
    if (g_mkdir_with_parents(dir, 0700) < 0) {
        int code = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "Could not create %s: %s", dir,
                    g_strerror(code));
        return FALSE;
    }
    g_autofree char *path = restore_path();
    return touch(path, error);
}

static void unmark_restore(void) {
    g_autofree char *path = restore_path();
    unlink(path);
}

static GDBusConnection *logind_bus(GError **error) {
    if (!system_bus)
        system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, error);
    return system_bus;
}

/* A compact alert in the style of a macOS one: icon on top, bold centered title, short centered text, and two
 * equal buttons side by side, the action in the accent color. It has no title bar: the bold heading is its
 * title, and the window title (for the overview and assistive tools) says the same. With no second label it
 * shows a single button that answers GTK_RESPONSE_ACCEPT. */
static GtkWidget *alert_new(const char *icon, const char *title, const char *detail, const char *cancel,
                            const char *action) {
    GtkWidget *dialog = g_object_new(GTK_TYPE_DIALOG, "use-header-bar", FALSE, "resizable", FALSE,
                                     "title", title, "window-position", GTK_WIN_POS_CENTER, NULL);
    gtk_window_set_keep_above(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_type_hint(GTK_WINDOW(dialog), GDK_WINDOW_TYPE_HINT_DIALOG);
    gtk_style_context_add_class(gtk_widget_get_style_context(dialog), "stillo-alert");
    if (GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(dialog)))
        gtk_window_set_titlebar(GTK_WINDOW(dialog), gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    else
        gtk_window_set_decorated(GTK_WINDOW(dialog), FALSE); /* no window manager title bar on Xorg either */

    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_box_set_spacing(GTK_BOX(area), 0);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    g_object_set(body, "margin-top", 22, "margin-start", 22, "margin-end", 22, "margin-bottom", 6, NULL);
    gtk_widget_set_size_request(body, 236, -1);
    GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 56);
    gtk_widget_set_margin_bottom(image, 6);
    gtk_box_pack_start(GTK_BOX(body), image, FALSE, FALSE, 0);
    g_autofree char *markup = g_markup_printf_escaped("<b>%s</b>", title);
    GtkWidget *heading = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(heading), markup);
    GtkWidget *text = gtk_label_new(detail);
    gtk_style_context_add_class(gtk_widget_get_style_context(text), "dim-label");
    PangoAttrList *small = pango_attr_list_new();
    pango_attr_list_insert(small, pango_attr_scale_new(0.9));
    gtk_label_set_attributes(GTK_LABEL(text), small);
    pango_attr_list_unref(small);
    for (GtkWidget **label = (GtkWidget *[]){heading, text, NULL}; *label; label++) {
        gtk_label_set_line_wrap(GTK_LABEL(*label), TRUE);
        gtk_label_set_justify(GTK_LABEL(*label), GTK_JUSTIFY_CENTER);
        gtk_label_set_max_width_chars(GTK_LABEL(*label), 30);
        gtk_box_pack_start(GTK_BOX(body), *label, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(area), body, FALSE, FALSE, 0);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_set_homogeneous(GTK_BOX(buttons), TRUE);
    g_object_set(buttons, "margin-top", 12, "margin-start", 18, "margin-end", 18, "margin-bottom", 18, NULL);
    gtk_box_pack_start(GTK_BOX(area), buttons, FALSE, FALSE, 0);
    if (cancel) {
        GtkWidget *no = gtk_button_new_with_mnemonic(cancel);
        gtk_box_pack_start(GTK_BOX(buttons), no, TRUE, TRUE, 0);
        g_object_set_data(G_OBJECT(dialog), "cancel", no);
    }
    GtkWidget *yes = gtk_button_new_with_mnemonic(action);
    gtk_style_context_add_class(gtk_widget_get_style_context(yes), "suggested-action");
    gtk_box_pack_start(GTK_BOX(buttons), yes, TRUE, TRUE, 0);
    g_object_set_data(G_OBJECT(dialog), "accept", yes);
    gtk_widget_show_all(area);
    return dialog;
}

static void respond(GtkButton *button, GtkDialog *dialog) {
    gtk_dialog_response(dialog, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "response")));
}

static GtkWidget *alert_button(GtkWidget *dialog, const char *which, int response) {
    GtkWidget *button = g_object_get_data(G_OBJECT(dialog), which);
    if (button) {
        g_object_set_data(G_OBJECT(button), "response", GINT_TO_POINTER(response));
        g_signal_connect(button, "clicked", G_CALLBACK(respond), dialog);
    }
    return button;
}

static void show_error(const char *what, const char *message) {
    GtkWidget *dialog = alert_new("dialog-error", what, message, NULL, "_OK");
    gtk_widget_grab_focus(alert_button(dialog, "accept", GTK_RESPONSE_ACCEPT));
    g_signal_connect(dialog, "response", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show(dialog);
}

/* ---- Shutdowns started elsewhere ---- */

static void take_shutdown_lock(void) {
    if (!system_bus || shutdown_lock >= 0)
        return;
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync(system_bus,
        "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit",
        g_variant_new("(ssss)", "shutdown", "Stillo", "Keep the open apps for the next login", "delay"),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &fds, NULL, &error);
    if (!reply) {
        g_message("Cannot delay shutdown to freeze the session: %s", error->message);
        return;
    }
    gint32 index;
    g_variant_get(reply, "(h)", &index);
    shutdown_lock = g_unix_fd_list_get(fds, index, NULL);
}

static void prepare_for_shutdown(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                                 const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    gboolean going;
    g_variant_get(parameters, "(b)", &going);
    if (!going) { // the shutdown was cancelled
        thaw();
        take_shutdown_lock();
        return;
    }
    g_autoptr(GError) error = NULL;
    if (!freeze(&error))
        g_warning("Could not freeze the session before shutdown: %s", error->message);
    if (shutdown_lock >= 0)
        close(shutdown_lock);
    shutdown_lock = -1;
}

void fg_session_init(void) {
    static gboolean done;
    if (done)
        return;
    done = TRUE;
    g_autoptr(GError) error = NULL;
    if (!logind_bus(&error)) {
        g_message("No system bus; shutdowns started elsewhere will not freeze the session: %s", error->message);
        return;
    }
    g_dbus_connection_signal_subscribe(system_bus, "org.freedesktop.login1", "org.freedesktop.login1.Manager",
        "PrepareForShutdown", "/org/freedesktop/login1", NULL, G_DBUS_SIGNAL_FLAGS_NONE, prepare_for_shutdown,
        NULL, NULL);
    take_shutdown_lock();
}

/* ---- Ending the session ---- */

static gboolean is_core(pid_t pid) {
    if (pid <= 1)
        return FALSE;
    g_autofree char *path = g_strdup_printf("/proc/%d/comm", (int)pid);
    g_autofree char *comm = NULL;
    return g_file_get_contents(path, &comm, NULL, NULL) && g_str_has_prefix(comm, "stillo-core");
}

static pid_t parent_of(pid_t pid) {
    g_autofree char *path = g_strdup_printf("/proc/%d/stat", (int)pid);
    g_autofree char *stat = NULL;
    if (!g_file_get_contents(path, &stat, NULL, NULL))
        return 0;
    const char *end = strrchr(stat, ')'); // the command name may contain spaces and parentheses
    int parent = 0;
    if (!end || sscanf(end + 1, " %*c %d", &parent) != 1)
        return 0;
    return parent;
}

static pid_t core_pid(void) {
    gint64 pid = 0;
    const char *env = g_getenv("STILLO_CORE_PID");
    if (env && g_ascii_string_to_signed(env, 10, 2, G_MAXINT, &pid, NULL) && is_core((pid_t)pid))
        return (pid_t)pid;
    pid_t keeper = getppid();
    pid_t core = keeper > 1 ? parent_of(keeper) : 0;
    return is_core(core) ? core : 0;
}

static void log_out(void) {
    g_autoptr(GError) error = NULL;
    pid_t core = core_pid();
    if (!core) {
        show_error("Could not log out", "The Stillo session process was not found.");
        return;
    }
    if (!freeze(&error)) {
        show_error("Could not log out", error->message);
        return;
    }
    if (kill(core, SIGTERM) < 0) {
        int code = errno;
        thaw();
        show_error("Could not log out", g_strerror(code));
    }
}

static void power_done(GObject *source, GAsyncResult *result, gpointer data) {
    Action action = GPOINTER_TO_INT(data);
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply)
        return;
    thaw();
    if (action == ACTION_RESTORE)
        unmark_restore();
    g_dbus_error_strip_remote_error(error);
    show_error(action == ACTION_POWER_OFF ? "Could not power off" : "Could not restart", error->message);
}

static void power(Action action) {
    const char *failed = action == ACTION_POWER_OFF ? "Could not power off" : "Could not restart";
    g_autoptr(GError) error = NULL;
    if (!logind_bus(&error)) {
        show_error(failed, error->message);
        return;
    }
    if (action == ACTION_RESTORE && !mark_restore(&error)) {
        show_error(failed, error->message);
        return;
    }
    if (!freeze(&error)) {
        if (action == ACTION_RESTORE)
            unmark_restore();
        show_error(failed, error->message);
        return;
    }
    // No timeout: polkit may ask for a password first.
    g_dbus_connection_call(system_bus, "org.freedesktop.login1", "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager", action == ACTION_POWER_OFF ? "PowerOff" : "Reboot",
        g_variant_new("(b)", TRUE), NULL, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL,
        power_done, GINT_TO_POINTER(action));
}

static void confirmed(GtkDialog *dialog, int response, gpointer data) {
    gtk_widget_destroy(GTK_WIDGET(dialog));
    asking = FALSE;
    if (response != GTK_RESPONSE_ACCEPT)
        return;
    Action action = GPOINTER_TO_INT(data);
    if (action == ACTION_LOG_OUT)
        log_out();
    else
        power(action);
}

static void ask(GtkMenuItem *item, gpointer data) {
    (void)item;
    if (asking)
        return;
    const ActionText *text = &texts[GPOINTER_TO_INT(data)];
    GtkWidget *dialog = alert_new(texts[GPOINTER_TO_INT(data)].icon, text->title, text->detail, "_Cancel",
                                  text->confirm);
    gtk_window_set_title(GTK_WINDOW(dialog), text->name);
    GtkWidget *cancel = alert_button(dialog, "cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *accept = alert_button(dialog, "accept", GTK_RESPONSE_ACCEPT);
    atk_object_set_name(gtk_widget_get_accessible(accept), text->name);
    // Cancel keeps the focus, so a stray Enter does not end the session; Escape cancels too.
    gtk_widget_grab_focus(cancel);
    g_signal_connect(dialog, "response", G_CALLBACK(confirmed), data);
    asking = TRUE;
    gtk_widget_show(dialog);
}

static void lock(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    char *argv[] = {"stillo-core", "--lock", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        show_error("Could not lock the screen", error->message);
}

void fg_session_lock(void) {
    lock(NULL, NULL);
}

/* The quick settings panel asks through the same confirmation as the old session menu. */
void fg_session_request(FgSessionAction action) {
    static const Action map[] = {[FG_SESSION_LOG_OUT] = ACTION_LOG_OUT, [FG_SESSION_RESTART] = ACTION_RESTART,
                                 [FG_SESSION_RESTORE] = ACTION_RESTORE, [FG_SESSION_POWER_OFF] = ACTION_POWER_OFF};
    ask(NULL, GINT_TO_POINTER(map[action]));
}

static GtkWidget *item(GtkWidget *menu, const char *label, const char *name, const char *description) {
    GtkWidget *entry = gtk_menu_item_new_with_mnemonic(label);
    AtkObject *accessible = gtk_widget_get_accessible(entry);
    atk_object_set_name(accessible, name);
    atk_object_set_description(accessible, description);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), entry);
    return entry;
}

GtkWidget *fg_session_button_new(void) {
    GtkWidget *menu = gtk_menu_new();
    g_signal_connect(item(menu, "Loc_k", "Lock screen", "Lock the screen without closing apps"), "activate",
                     G_CALLBACK(lock), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    for (int i = ACTION_LOG_OUT; i <= ACTION_POWER_OFF; i++)
        g_signal_connect(item(menu, texts[i].label, texts[i].name, texts[i].title), "activate", G_CALLBACK(ask),
                         GINT_TO_POINTER(i));
    gtk_widget_show_all(menu);

    GtkWidget *button = gtk_menu_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_menu_button_set_popup(GTK_MENU_BUTTON(button), menu);
    gtk_widget_set_halign(menu, GTK_ALIGN_END);
    GtkWidget *image = gtk_image_new_from_icon_name("system-shutdown-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 17);
    GtkWidget *arrow = gtk_bin_get_child(GTK_BIN(button));
    if (arrow)
        gtk_container_remove(GTK_CONTAINER(button), arrow);
    gtk_container_add(GTK_CONTAINER(button), image);
    gtk_widget_set_tooltip_text(button, "Lock, log out, restart or power off");
    atk_object_set_name(gtk_widget_get_accessible(button), "Session menu");
    return button;
}
