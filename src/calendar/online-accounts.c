/* stillo-online-accounts: shows GNOME Online Accounts' own sign-in for one provider, then exits.
 *   stillo-online-accounts add google|ms_graph
 *   stillo-online-accounts refresh <account id>
 * GNOME Online Accounts draws the dialogs (GTK 4) and opens the browser for Google's or Microsoft's sign-in;
 * it stores the result in the keyring. This program never sees a password or token. */
#define GOA_API_IS_SUBJECT_TO_CHANGE
#define GOA_BACKEND_API_IS_SUBJECT_TO_CHANGE
#include <goabackend/goabackend.h>
#include <adwaita.h>
#include <gtk/gtk.h>

static char *verb, *target;
static int status = 1;

static void finished(GObject *source, GAsyncResult *result, gpointer data) {
    GApplication *app = data;
    GError *error = NULL;
    static gboolean done;
    if (done) return; /* GNOME Online Accounts can answer twice (seen after "Sign in again") */
    done = TRUE;
    if (g_str_equal(verb, "add")) {
        GoaObject *object = goa_provider_add_account_finish(GOA_PROVIDER(source), result, &error);
        if (object) {
            status = 0;
            g_object_unref(object);
        }
    } else if (goa_provider_refresh_account_finish(GOA_PROVIDER(source), result, &error)) {
        status = 0;
    }
    if (error && !g_error_matches(error, GOA_ERROR, GOA_ERROR_DIALOG_DISMISSED) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_printerr("stillo-online-accounts: %s\n", error->message);
    g_clear_error(&error);
    /* The hidden parent window would keep the program (and a finished dialog) around: end now. */
    g_application_release(app);
    g_application_quit(app);
}

static void activate(GApplication *app, gpointer data) {
    (void)data;
    GError *error = NULL;
    GoaClient *client = goa_client_new_sync(NULL, &error);
    if (!client) {
        g_printerr("stillo-online-accounts: GNOME Online Accounts is not running: %s\n", error->message);
        g_error_free(error);
        return;
    }
    /* A plain parent window, so the dialogs have something to sit on; it stays out of sight behind them. */
    GtkWidget *parent = gtk_application_window_new(GTK_APPLICATION(app));
    gtk_window_set_title(GTK_WINDOW(parent), "Online Accounts");
    gtk_window_set_default_size(GTK_WINDOW(parent), 1, 1);
    gtk_window_set_decorated(GTK_WINDOW(parent), FALSE);
    if (g_str_equal(verb, "add")) {
        GoaProvider *provider = goa_provider_get_for_provider_type(target);
        if (!provider) {
            g_printerr("stillo-online-accounts: no provider %s\n", target);
            return;
        }
        g_application_hold(app);
        goa_provider_add_account(provider, client, parent, NULL, finished, app);
    } else {
        GoaObject *object = goa_client_lookup_by_id(client, target);
        GoaAccount *account = object ? goa_object_peek_account(object) : NULL;
        GoaProvider *provider = account ? goa_provider_get_for_provider_type(goa_account_get_provider_type(account)) : NULL;
        if (!provider) {
            g_printerr("stillo-online-accounts: no account %s\n", target);
            return;
        }
        g_application_hold(app);
        goa_provider_refresh_account(provider, client, object, parent, NULL, finished, app);
    }
}

int main(int argc, char **argv) {
    if (argc != 3 || (g_strcmp0(argv[1], "add") && g_strcmp0(argv[1], "refresh"))) {
        g_printerr("usage: stillo-online-accounts add google|ms_graph\n       stillo-online-accounts refresh ID\n");
        return 2;
    }
    verb = argv[1];
    target = argv[2];
    g_set_application_name("Online Accounts");
    /* Adwaita: GNOME Online Accounts' dialogs are libadwaita widgets and need its style and dark mode. */
    AdwApplication *app = adw_application_new("org.stillo.OnlineAccounts", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return status;
}
