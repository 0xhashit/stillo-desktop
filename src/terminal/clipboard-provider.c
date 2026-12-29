#include "clipboard-provider.h"
#include <gio/gdesktopappinfo.h>
#include <string.h>

static char **command_for(const char *program, const char *argument) {
    if (!program || !*program || (!g_path_is_absolute(program) && strchr(program, G_DIR_SEPARATOR)))
        return NULL;
    char *path = g_find_program_in_path(program);
    if (!path) return NULL;
    char **argv = g_new0(char *, argument ? 3 : 2);
    argv[0] = path;
    if (argument) argv[1] = g_strdup(argument);
    return argv;
}

static char **gpaste_command(void) {
    /* Some distributions split the CLI and graphical tool into separate packages. */
    g_autoptr(GDesktopAppInfo) app = g_desktop_app_info_new("org.gnome.GPaste.Ui.desktop");
    char **direct = app ? command_for(g_app_info_get_executable(G_APP_INFO(app)), NULL) : NULL;
    if (!direct) direct = command_for("gpaste-ui", NULL);
    if (!direct) return NULL;
    char **client = command_for("gpaste-client", "ui");
    if (client) {
        g_strfreev(direct);
        return client;
    }
    return direct;
}

char **fg_history_resolve(const char *provider, const char *const *custom, const char **name) {
    if (name) *name = NULL;
    if (!provider || g_str_equal(provider, "disabled")) return NULL;
    gboolean automatic = g_str_equal(provider, "auto");
    char **argv = NULL;
    const char *label = NULL;
    if (automatic || g_str_equal(provider, "gpaste")) {
        argv = gpaste_command();
        label = "GPaste";
    }
    if (!argv && (automatic || g_str_equal(provider, "copyq"))) {
        argv = command_for("copyq", "show");
        label = "CopyQ";
    }
    if (g_str_equal(provider, "custom") && custom && custom[0]) {
        g_auto(GStrv) executable = command_for(custom[0], NULL);
        if (executable) {
            argv = g_strdupv((char **)custom);
            g_free(argv[0]);
            argv[0] = g_steal_pointer(&executable[0]);
            label = "Custom command";
        }
    }
    if (name && argv) *name = label;
    return argv;
}

char **fg_history_from_settings(GSettings *settings, const char **name) {
    g_autofree char *provider = g_settings_get_string(settings, "clipboard-history-provider");
    g_auto(GStrv) custom = g_settings_get_strv(settings, "clipboard-history-command");
    return fg_history_resolve(provider, (const char *const *)custom, name);
}

static void failure(GtkWindow *window, const char *message) {
    GtkWidget *dialog = gtk_message_dialog_new(window, GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                               "Could not open clipboard history");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

static void finished(GObject *source, GAsyncResult *result, gpointer data) {
    GWeakRef *ref = data;
    g_autoptr(GtkWindow) parent = g_weak_ref_get(ref);
    g_weak_ref_clear(ref);
    g_free(ref);
    g_autoptr(GError) error = NULL;
    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error) && parent) {
        g_autofree char *message = g_strdup_printf("%s. Check that the selected clipboard manager is running.",
                                                   error->message);
        failure(parent, message);
    }
}

void fg_history_launch(GtkWindow *parent, GSettings *settings) {
    g_auto(GStrv) argv = fg_history_from_settings(settings, NULL);
    if (!argv) {
        failure(parent, "Choose an installed clipboard history provider in settings.");
        return;
    }
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_newv((const char *const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    if (!child) {
        failure(parent, error->message);
        return;
    }
    GWeakRef *ref = g_new(GWeakRef, 1);
    g_weak_ref_init(ref, parent);
    g_subprocess_wait_check_async(child, NULL, finished, ref);
}
