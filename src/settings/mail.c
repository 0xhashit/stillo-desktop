#include "settings.h"
#include <glib/gstdio.h>
#include <string.h>

/* Settings > Mail: the accounts and options of Stillo Mail (org.stillo.mail), which ships as its own package.
 * Everything that talks to a mail server or the keyring runs in the stillo-mail-setup helper; a password goes
 * to it on standard input and is never written down here. */

#ifdef STILLO_APP_PREFERENCES
#include "app-preferences.h"
#define HELPER "/proc/self/exe"
#define SETUP_COMMAND HELPER, "--mail-setup"
#define AUTOSTART "org.stillo.Mail-standalone.desktop"
#else
#define HELPER STILLO_LIBEXEC "/stillo-mail-setup"
#define SETUP_COMMAND HELPER
#define AUTOSTART "org.stillo.Mail.desktop"
#endif

static GSettings *mail;
static char *sub; /* "add", "add:PROVIDER", "account:ID", "blocked" or NULL */
static GKeyFile *providers;
static GFileMonitor *monitor;
static gboolean busy; /* the helper is signing in */
static char *problem; /* why the last sign-in failed, shown on the page */

/* What was typed while adding an account; it outlives a rebuild of the page. */
static struct {
    char *address, *name, *login, *password, *host[2], *port[2], *security[2], *user[2];
    gboolean servers; /* the servers are typed by hand */
} form;

static const struct { const char *id, *tint; } shown_providers[] = {
    {"gmail", "red"}, {"icloud", "blue"}, {"yahoo", "purple"}, {"gmx", "indigo"}, {"webde", "yellow"}, {"proton", "purple"},
    {"aol", "graphite"}, {"zoho", "orange"}, {"fastmail", "teal"}, {"qq", "green"}, {"netease", "red"}, {"outlook", "gray"},
};

static GSettings *mail_settings(void) {
#ifdef STILLO_APP_PREFERENCES
    extern GSettings *mail_prefs;
    mail = mail_prefs;
#else
    if (mail) return mail;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.mail", TRUE) : NULL;
    if (schema) mail = g_settings_new_full(schema, NULL, NULL);
#endif
    return mail;
}

gboolean fg_mail_available(void) {
    return mail_settings() && g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE);
}

static void wipe(char **s) {
    if (*s) memset(*s, 0, strlen(*s));
    g_clear_pointer(s, g_free);
}

static void form_clear(void) {
    wipe(&form.password);
    g_free(form.address);
    g_free(form.name);
    g_free(form.login);
    for (int i = 0; i < 2; i++) {
        g_free(form.host[i]);
        g_free(form.port[i]);
        g_free(form.security[i]);
        g_free(form.user[i]);
    }
    memset(&form, 0, sizeof form);
    g_clear_pointer(&problem, g_free);
}

static void open_sub(const char *name) {
    char *to = g_strdup(name);
    g_free(sub);
    sub = to;
    if (!sub || !g_str_has_prefix(sub, "add")) form_clear();
    g_clear_pointer(&problem, g_free);
    fg_rebuild();
}

#ifdef STILLO_APP_PREFERENCES
void fg_mail_add_account(void) {
    if (!busy && !sub && fg_settings_window) open_sub("add");
}
#endif

static void back(void) { open_sub(NULL); }
static void back_to_add(void) {
    /* A password or server entered for one provider never carries over to another. */
    g_autofree char *address = g_steal_pointer(&form.address);
    form_clear();
    form.address = g_steal_pointer(&address);
    open_sub("add");
}
static void open_clicked(GtkButton *b, gpointer name) { (void)b; open_sub(name); }
static void leave(void) {
    if (sub) form_clear();
    g_clear_pointer(&sub, g_free);
}

static GtkWidget *button(const char *text, GCallback cb, const char *data, const char *style) {
    GtkWidget *b = gtk_button_new_with_label(text);
    if (style) gtk_style_context_add_class(gtk_widget_get_style_context(b), style);
    g_signal_connect_data(b, "clicked", cb, g_strdup(data), (GClosureNotify)(void (*)(void))g_free, 0);
    return b;
}

static GtkWidget *hint(GtkWidget *group, const char *text) {
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_line_wrap(GTK_LABEL(w), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(group)), w, FALSE, FALSE, 0);
    return w;
}

static void open_url(GtkButton *b, gpointer url) {
    (void)b;
    g_autoptr(GError) e = NULL;
    if (!gtk_show_uri_on_window(fg_settings_window, url, GDK_CURRENT_TIME, &e)) fg_error(e->message);
}

/* ---- the accounts file: read here, changed only by the helper and Mail ---- */

static char *accounts_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "mail", "accounts.ini", NULL);
}

static GKeyFile *accounts(void) {
    GKeyFile *k = g_key_file_new();
    g_autofree char *path = accounts_path();
    g_key_file_load_from_file(k, path, 0, NULL);
    return k;
}

static char *get(GKeyFile *k, const char *group, const char *key) {
    char *v = g_key_file_get_string(k, group, key, NULL);
    return v ? v : g_strdup("");
}

/* Only what the pages show; a name typed on the open page must not rebuild it under the cursor. */
static char *accounts_state(void) {
    g_autoptr(GKeyFile) k = accounts();
    g_auto(GStrv) ids = g_key_file_get_groups(k, NULL);
    GString *s = g_string_new(NULL);
    for (int i = 0; ids[i]; i++) {
        g_autofree char *p = get(k, ids[i], "problem"), *n = get(k, ids[i], "needs-password");
        g_string_append_printf(s, "%s|%s|%s\n", ids[i], p, n);
    }
    return g_string_free(s, FALSE);
}

static char *last_state;

static void accounts_changed(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent ev, gpointer data) {
    (void)m; (void)f; (void)o; (void)data;
    if (ev == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED || ev == G_FILE_MONITOR_EVENT_CHANGED) return;
    char *now = accounts_state();
    gboolean same = g_strcmp0(now, last_state) == 0;
    g_free(last_state);
    last_state = now;
    if (!same && !busy && fg_settings_page == MAIL && !(sub && g_str_has_prefix(sub, "add"))) fg_refresh_later();
}

static void watch(void) {
    if (monitor) return;
    g_autofree char *path = accounts_path(), *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GFile) f = g_file_new_for_path(path);
    last_state = accounts_state();
    monitor = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(accounts_changed), NULL);
}

/* ---- running the helper ---- */

typedef void (*Done)(gboolean ok, const char *out, const char *err, const char *data);
typedef struct { Done done; char *data; } Run;

static void run_done(GObject *source, GAsyncResult *result, gpointer data) {
    Run *r = data;
    g_autofree char *out = NULL, *err = NULL;
    g_autoptr(GError) e = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, &err, &e) &&
                  g_subprocess_get_successful(G_SUBPROCESS(source));
    if (err) g_strstrip(err);
    if (r->done) r->done(ok, out ? out : "", e ? e->message : err && *err ? err : "That did not work.", r->data);
    g_free(r->data);
    g_free(r);
}

static void run(const char *input, Done done, const char *data, const char *what, const char *a, const char *b) {
    const char *argv[] = {SETUP_COMMAND, what, a, a ? b : NULL, NULL};
    g_autoptr(GError) e = NULL;
    g_autoptr(GSubprocess) p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &e);
    if (!p) {
        if (done) done(FALSE, "", e->message, data);
        return;
    }
    Run *r = g_new0(Run, 1);
    r->done = done;
    r->data = g_strdup(data);
    g_subprocess_communicate_utf8_async(p, input ? input : "", NULL, run_done, r);
}

static void load_providers(void) {
    if (providers) return;
    providers = g_key_file_new();
    g_autofree char *out = NULL;
    const char *argv[] = {SETUP_COMMAND, "providers", NULL};
    if (g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL) && out)
        g_key_file_load_from_data(providers, out, -1, 0, NULL);
}

static int screen_scale(void) {
    GdkDisplay *d = gdk_display_get_default();
    int scale = 1;
    for (int i = 0; i < gdk_display_get_n_monitors(d); i++) scale = MAX(scale, gdk_monitor_get_scale_factor(gdk_display_get_monitor(d, i)));
    return scale;
}

static const char *tint_of(const char *provider) {
    for (guint i = 0; i < G_N_ELEMENTS(shown_providers); i++)
        if (g_strcmp0(shown_providers[i].id, provider) == 0) return shown_providers[i].tint;
    return "blue";
}

/* The provider's own logo, or a tinted envelope for one without. */
static GtkWidget *logo(const char *provider) {
    int scale = screen_scale();
#ifdef STILLO_APP_PREFERENCES
    g_autofree char *file = g_strdup_printf("/org/stillo/app/providers/%s.svg", provider && *provider ? provider : "other");
    g_autoptr(GdkPixbuf) p = gdk_pixbuf_new_from_resource_at_scale(file, 32 * scale, 32 * scale, TRUE, NULL);
#else
    g_autofree char *file = g_strdup_printf(STILLO_SETTINGS_DATA "/mail-providers/%s.svg", provider && *provider ? provider : "other");
    g_autoptr(GdkPixbuf) p = gdk_pixbuf_new_from_file_at_size(file, 32 * scale, 32 * scale, NULL);
#endif
    if (!p) return fg_tile("mail-unread-symbolic", tint_of(provider));
    cairo_surface_t *surface = gdk_cairo_surface_create_from_pixbuf(p, scale, NULL);
    GtkWidget *image = gtk_image_new_from_surface(surface);
    cairo_surface_destroy(surface);
    gtk_widget_set_valign(image, GTK_ALIGN_CENTER);
    return image;
}

/* ---- form fields ---- */

static void typed(GtkEditable *e, gpointer field) {
    char **to = field;
    if (to == &form.password) wipe(to);
    g_free(*to);
    *to = g_strdup(gtk_entry_get_text(GTK_ENTRY(e)));
}

static GtkWidget *field(GtkWidget *group, const char *title, const char *detail, const char *placeholder, char **value, GCallback enter) {
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(e), 28);
    if (placeholder) gtk_entry_set_placeholder_text(GTK_ENTRY(e), placeholder);
    if (*value) gtk_entry_set_text(GTK_ENTRY(e), *value);
    if (value == &form.password) {
        gtk_entry_set_visibility(GTK_ENTRY(e), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(e), GTK_INPUT_PURPOSE_PASSWORD);
    } else if (value == &form.address) gtk_entry_set_input_purpose(GTK_ENTRY(e), GTK_INPUT_PURPOSE_EMAIL);
    g_signal_connect(e, "changed", G_CALLBACK(typed), value);
    if (enter) g_signal_connect(e, "activate", enter, NULL);
    gtk_widget_set_sensitive(e, !busy);
    fg_row(group, title, detail, e);
    return e;
}

static gboolean focus_now(gpointer w) {
    if (gtk_widget_get_mapped(w)) gtk_widget_grab_focus(w);
    g_object_unref(w);
    return G_SOURCE_REMOVE;
}
static void focus_later(GtkWidget *w) { g_idle_add(focus_now, g_object_ref(w)); }

static gboolean has(const char *s) { return s && *s; }

static void show_problem(GtkWidget *group) {
    if (problem) fg_icon_row(group, fg_tile("emblem-important-symbolic", "red"), "That did not work", problem, NULL, FALSE);
}

static void set_problem(const char *text) {
    g_free(problem);
    problem = g_strdup(text);
}

/* ---- adding an account ---- */

static void added(gboolean ok, const char *out, const char *err, const char *data) {
    (void)out; (void)data;
    busy = FALSE;
    if (ok) {
        g_clear_pointer(&sub, g_free);
        form_clear();
    } else set_problem(err);
    if (fg_settings_page == MAIL) fg_refresh_later();
    else form_clear();
}

static void add_now(void) {
    if (busy) return;
    if (!has(form.address) || !strchr(form.address, '@') || !has(form.password)) {
        set_problem("Fill in the mail address and the password.");
        fg_rebuild();
        return;
    }
    const char *provider = sub && g_str_has_prefix(sub, "add:") ? sub + 4 : "other";
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *address = g_strstrip(g_strdup(form.address));
    g_key_file_set_string(k, "account", "email", address);
    if (has(form.name)) g_key_file_set_string(k, "account", "name", form.name);
    if (has(form.login) && g_str_equal(provider, "icloud")) g_key_file_set_string(k, "account", "login", form.login);
    if (!g_str_equal(provider, "other")) g_key_file_set_string(k, "account", "provider", provider);
    else {
        static const char *const which[] = {"imap", "smtp"};
        for (int i = 0; i < 2; i++) {
            g_autofree char *host = g_strconcat(which[i], "-host", NULL), *port = g_strconcat(which[i], "-port", NULL);
            g_autofree char *security = g_strconcat(which[i], "-security", NULL), *user = g_strconcat(which[i], "-user", NULL);
            if (has(form.host[i])) g_key_file_set_string(k, "account", host, form.host[i]);
            if (has(form.port[i])) g_key_file_set_string(k, "account", port, form.port[i]);
            if (has(form.security[i])) g_key_file_set_string(k, "account", security, form.security[i]);
            if (has(form.user[i])) g_key_file_set_string(k, "account", user, form.user[i]);
        }
    }
    g_key_file_set_string(k, "account", "password", form.password);
    char *text = g_key_file_to_data(k, NULL, NULL);
    busy = TRUE;
    g_clear_pointer(&problem, g_free);
    run(text, added, NULL, "add", NULL, NULL);
    wipe(&text);
    fg_rebuild();
}

static void add_clicked(GtkWidget *w, gpointer data) { (void)w; (void)data; add_now(); }

static void take(GKeyFile *k, const char *key, char **to) {
    g_free(*to);
    *to = g_key_file_get_string(k, "account", key, NULL);
}

static void discovered(gboolean ok, const char *out, const char *err, const char *data) {
    (void)data;
    busy = FALSE;
    if (g_strcmp0(sub, "add") || fg_settings_page != MAIL) return;
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *provider = NULL;
    if (ok && g_key_file_load_from_data(k, out, -1, 0, NULL)) {
        provider = g_key_file_get_string(k, "account", "provider", NULL);
        take(k, "imap-host", &form.host[0]);
        take(k, "imap-port", &form.port[0]);
        take(k, "imap-security", &form.security[0]);
        take(k, "imap-user", &form.user[0]);
        take(k, "smtp-host", &form.host[1]);
        take(k, "smtp-port", &form.port[1]);
        take(k, "smtp-security", &form.security[1]);
        take(k, "smtp-user", &form.user[1]);
        form.servers = !g_key_file_get_boolean(k, "account", "sure", NULL);
    } else {
        form.servers = TRUE;
        if (strstr(err, "complete mail address")) {
            set_problem(err);
            fg_rebuild();
            return;
        }
    }
    load_providers();
    g_autofree char *to = g_strconcat("add:", provider && g_key_file_has_group(providers, provider) ? provider : "other", NULL);
    open_sub(to);
}

static void find_servers(GtkWidget *w, gpointer data) {
    (void)w; (void)data;
    if (busy || !has(form.address)) return;
    g_autofree char *address = g_strstrip(g_strdup(form.address));
    busy = TRUE;
    run(NULL, discovered, NULL, "discover", address, NULL);
    fg_rebuild();
}

static GtkWidget *spinner(void) {
    GtkWidget *s = gtk_spinner_new();
    gtk_spinner_start(GTK_SPINNER(s));
    return s;
}

static void add_page(GtkWidget *body) {
    fg_detail_header("Add Account", back);
    load_providers();
    GtkWidget *g = fg_group(body, "Mail address");
    show_problem(g);
    GtkWidget *e = field(g, "Your address", "Mail finds the provider and its servers.", "name@example.com", &form.address, G_CALLBACK(find_servers));
    focus_later(e);
    if (busy) fg_row(g, "Looking for the servers…", NULL, spinner());
    else fg_row(g, "", NULL, button("Continue", G_CALLBACK(find_servers), NULL, "suggested-action"));

    GtkWidget *list = fg_group(body, "Or choose a provider");
    for (guint i = 0; i < G_N_ELEMENTS(shown_providers); i++) {
        const char *id = shown_providers[i].id;
        g_autofree char *name = g_key_file_get_string(providers, id, "name", NULL);
        if (!name) continue;
        gboolean can = g_key_file_has_key(providers, id, "password-name", NULL);
        GtkWidget *row = fg_icon_row(list, logo(id), name, can ? NULL : "Not possible, see why", fg_chevron(), TRUE);
        g_signal_connect_data(row, "clicked", G_CALLBACK(open_clicked), g_strconcat("add:", id, NULL), (GClosureNotify)(void (*)(void))g_free, 0);
    }
    GtkWidget *row = fg_icon_row(list, fg_tile("network-server-symbolic", "graphite"), "Other", "Any provider with IMAP and SMTP", fg_chevron(), TRUE);
    g_signal_connect_data(row, "clicked", G_CALLBACK(open_clicked), g_strdup("add:other"), (GClosureNotify)(void (*)(void))g_free, 0);
}

static void security_changed(GtkComboBox *box, gpointer value) {
    char **to = value;
    g_free(*to);
    *to = g_strdup(gtk_combo_box_get_active_id(box));
}

static void edit_servers(GtkButton *b, gpointer data) {
    (void)b; (void)data;
    form.servers = TRUE;
    fg_rebuild();
}

static void server_fields(GtkWidget *body, int i) {
    GtkWidget *g = fg_group(body, i ? "Outgoing mail (SMTP)" : "Incoming mail (IMAP)");
    field(g, "Server", NULL, i ? "smtp.example.com" : "imap.example.com", &form.host[i], NULL);
    GtkWidget *box = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), "tls", i ? "TLS (465)" : "TLS (993)");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), "starttls", i ? "STARTTLS (587)" : "STARTTLS (143)");
    if (!has(form.security[i])) {
        g_free(form.security[i]);
        form.security[i] = g_strdup("tls");
    }
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), form.security[i]);
    g_signal_connect(box, "changed", G_CALLBACK(security_changed), &form.security[i]);
    fg_row(g, "Encryption", "Mail never signs in without it.", box);
    field(g, "Port", NULL, "Usual one", &form.port[i], NULL);
    field(g, "User name", NULL, "Your address", &form.user[i], NULL);
}

/* iCloud with an own domain signs in with the iCloud address; the row appears for such an address. */
static void own_domain(GtkEditable *e, gpointer row) {
    const char *at = strrchr(gtk_entry_get_text(GTK_ENTRY(e)), '@');
    g_autofree char *domains = g_key_file_get_string(providers, "icloud", "domains", NULL);
    g_auto(GStrv) known = g_strsplit(domains ? domains : "", " ", -1);
    g_autofree char *domain = g_strstrip(g_ascii_strdown(at ? at + 1 : "", -1));
    gboolean part = !strchr(domain, '.') || g_str_has_suffix(domain, ".");
    for (int i = 0; known[i]; i++) part |= g_str_has_prefix(known[i], domain); /* still being typed */
    gtk_widget_set_visible(row, !part);
}

static void sign_in_page(GtkWidget *body, const char *id) {
    load_providers();
    gboolean other = g_str_equal(id, "other");
    g_autofree char *name = other ? NULL : g_key_file_get_string(providers, id, "name", NULL);
    g_autofree char *steps = g_key_file_get_string(providers, id, "steps", NULL);
    g_autofree char *url = g_key_file_get_string(providers, id, "password-url", NULL);
    g_autofree char *secret = g_key_file_get_string(providers, id, "password-name", NULL);
    fg_detail_header_from(name ? name : "Other Account", "Add Account", back_to_add);
    if (!other && !secret) {
        GtkWidget *g = fg_group(body, NULL);
        fg_icon_row(g, fg_tile("dialog-information-symbolic", "gray"), "Cannot be added", steps, NULL, FALSE);
        return;
    }
    if (steps) {
        GtkWidget *g = fg_group(body, "Before you sign in");
        g_autofree char *title = g_strcmp0(secret, "Password") ? g_strdup_printf("Get your %c%s", g_ascii_tolower(*secret), secret + 1) : g_strdup("Allow mail apps");
        fg_row(g, title, steps, url ? button("Open Page", G_CALLBACK(open_url), url, NULL) : NULL);
    }
    GtkWidget *g = fg_group(body, "Account");
    show_problem(g);
    GtkWidget *address = field(g, "Mail address", NULL, "name@example.com", &form.address, NULL);
    if (g_str_equal(id, "icloud")) {
        GtkWidget *login = field(g, "iCloud address", "For signing in. It ends in @icloud.com, @me.com or @mac.com.", "name@icloud.com", &form.login, NULL), *row = gtk_widget_get_parent(login);
        gtk_widget_show_all(row);
        gtk_widget_set_no_show_all(row, TRUE);
        g_signal_connect_object(address, "changed", G_CALLBACK(own_domain), row, 0);
        own_domain(GTK_EDITABLE(address), row);
    }
    if (!form.name) form.name = g_strdup(g_strcmp0(g_get_real_name(), "Unknown") ? g_get_real_name() : "");
    field(g, "Your name", "People you write to see it.", NULL, &form.name, NULL);
    GtkWidget *password = field(g, secret ? secret : "Password", "Kept in the keyring, on this computer only.", NULL, &form.password, G_CALLBACK(add_clicked));
    focus_later(has(form.address) ? password : address);
    if (other) {
        if (form.servers || !has(form.host[0])) {
            form.servers = TRUE; /* stay open while they are typed */
            server_fields(body, 0);
            server_fields(body, 1);
        } else {
            GtkWidget *s = fg_group(body, "Servers");
            g_autofree char *found = g_strdup_printf("%s and %s", form.host[0], has(form.host[1]) ? form.host[1] : "?");
            fg_row(s, "Found", found, button("Edit", G_CALLBACK(edit_servers), NULL, NULL));
        }
        g = fg_group(body, NULL);
    }
    if (busy) fg_row(g, "Signing in…", NULL, spinner());
    else fg_row(g, "", NULL, button("Sign In", G_CALLBACK(add_clicked), NULL, "suggested-action"));
}

/* ---- one account ---- */

static void password_done(gboolean ok, const char *out, const char *err, const char *data) {
    (void)out; (void)data;
    busy = FALSE;
    wipe(&form.password);
    g_clear_pointer(&problem, g_free);
    if (!ok) set_problem(err);
    if (fg_settings_page == MAIL) fg_refresh_later();
}

static void password_now(GtkWidget *w, gpointer data) {
    (void)w; (void)data;
    if (busy || !has(form.password) || !sub || !g_str_has_prefix(sub, "account:")) return;
    busy = TRUE;
    run(form.password, password_done, NULL, "password", sub + strlen("account:"), NULL);
    fg_rebuild();
}

static void text_failed(gboolean ok, const char *out, const char *err, const char *data) {
    (void)out; (void)data;
    if (!ok) fg_error(err);
}

static gboolean text_left(GtkWidget *w, GdkEvent *ev, gpointer key) {
    (void)ev;
    const char *id = g_object_get_data(G_OBJECT(w), "id"), *was = g_object_get_data(G_OBJECT(w), "was");
    g_autofree char *now = NULL;
    if (GTK_IS_TEXT_VIEW(w)) {
        GtkTextIter a, b;
        GtkTextBuffer *t = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w));
        gtk_text_buffer_get_bounds(t, &a, &b);
        now = gtk_text_buffer_get_text(t, &a, &b, FALSE);
    } else now = g_strdup(gtk_entry_get_text(GTK_ENTRY(w)));
    if (g_strcmp0(now, was)) {
        run(now, text_failed, NULL, "set", id, key);
        g_object_set_data_full(G_OBJECT(w), "was", g_steal_pointer(&now), g_free);
    }
    return FALSE;
}
static void text_entered(GtkWidget *w, gpointer key) { text_left(w, NULL, key); }
static void text_gone(GtkWidget *w, gpointer key) { text_left(w, NULL, key); }

static void keep_text(GtkWidget *w, const char *id, const char *key, const char *value) {
    g_object_set_data_full(G_OBJECT(w), "id", g_strdup(id), g_free);
    g_object_set_data_full(G_OBJECT(w), "was", g_strdup(value), g_free);
    g_signal_connect(w, "focus-out-event", G_CALLBACK(text_left), (gpointer)key);
    g_signal_connect(w, "unmap", G_CALLBACK(text_gone), (gpointer)key);
    if (GTK_IS_ENTRY(w)) g_signal_connect(w, "activate", G_CALLBACK(text_entered), (gpointer)key);
}

static void make_default(GtkButton *b, gpointer id) {
    (void)b;
    g_settings_set_string(mail, "default-account", id);
    fg_refresh_later();
}

static void remove_done(gboolean ok, const char *out, const char *err, const char *data) {
    (void)out; (void)data;
    if (!ok) fg_error(err);
    g_clear_pointer(&sub, g_free);
    if (fg_settings_page == MAIL) fg_refresh_later();
}

static void remove_answer(GtkDialog *d, int response, gpointer id) {
    if (response == GTK_RESPONSE_ACCEPT) {
        g_autofree char *now = g_settings_get_string(mail, "default-account");
        if (g_strcmp0(now, id) == 0) g_settings_reset(mail, "default-account");
        run(NULL, remove_done, NULL, "remove", id, NULL);
    }
    gtk_widget_destroy(GTK_WIDGET(d));
}

static void remove_clicked(GtkButton *b, gpointer id) {
    (void)b;
    g_autoptr(GKeyFile) k = accounts();
    g_autofree char *email = get(k, id, "email");
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_OTHER,
                                            GTK_BUTTONS_NONE, "Remove %s from Mail?", email);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask), "The mail stays with your provider. The copy on this computer, the saved password "
                                                                      "and messages that were not sent yet are deleted.");
    gtk_dialog_add_button(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *yes = gtk_dialog_add_button(GTK_DIALOG(ask), "Remove", GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(yes), "destructive-action");
    g_signal_connect_data(ask, "response", G_CALLBACK(remove_answer), g_strdup(id), (GClosureNotify)(void (*)(void))g_free, 0);
    gtk_widget_show_all(ask);
}

static void account_page(GtkWidget *body, const char *id) {
    g_autoptr(GKeyFile) k = accounts();
    g_autofree char *email = get(k, id, "email"), *name = get(k, id, "name"), *label = get(k, id, "label"), *signature = get(k, id, "signature");
    g_autofree char *trouble = get(k, id, "problem"), *provider = get(k, id, "provider"), *imap = get(k, id, "imap-host"), *smtp = get(k, id, "smtp-host");
    gboolean needs = g_key_file_get_boolean(k, id, "needs-password", NULL);
    load_providers();
    fg_detail_header(email, back);
    g_autofree char *secret = g_key_file_get_string(providers, provider, "password-name", NULL);
    g_autofree char *url = g_key_file_get_string(providers, provider, "password-url", NULL);

    if (needs || *trouble) {
        GtkWidget *g = fg_group(body, NULL);
        fg_icon_row(g, fg_tile("emblem-important-symbolic", needs ? "red" : "orange"), needs ? "Sign in again" : "Not up to date",
                    *trouble ? trouble : "The provider did not accept the saved password.", NULL, FALSE);
    }
    GtkWidget *g = fg_group(body, "Account");
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(e), 28);
    gtk_entry_set_text(GTK_ENTRY(e), name);
    keep_text(e, id, "name", name);
    fg_row(g, "Your name", "People you write to see it.", e);
    e = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(e), 28);
    gtk_entry_set_text(GTK_ENTRY(e), label);
    gtk_entry_set_placeholder_text(GTK_ENTRY(e), email);
    keep_text(e, id, "label", label);
    fg_row(g, "Label", "Shown in Mail’s sidebar, such as Work.", e);
    g_autofree char *others = get(k, id, "aliases");
    e = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(e), 28);
    gtk_entry_set_text(GTK_ENTRY(e), others);
    gtk_entry_set_placeholder_text(GTK_ENTRY(e), "me@my-domain.com");
    keep_text(e, id, "aliases", others);
    fg_row(g, "Other addresses", "More addresses of this mailbox to write from, separated by spaces.", e);
    g_autofree char *now = g_settings_get_string(mail, "default-account");
    g_auto(GStrv) ids = g_key_file_get_groups(k, NULL);
    if (g_strv_length(ids) > 1) {
        gboolean first = g_strcmp0(now, id) == 0 || ((!*now || !g_key_file_has_group(k, now)) && g_strcmp0(ids[0], id) == 0);
        fg_row(g, "New messages", first ? "New messages start with this account." : "Start new messages with this account.",
               first ? fg_check(TRUE) : button("Use by Default", G_CALLBACK(make_default), id, NULL));
    }

    g = fg_group(body, "Signature");
    GtkWidget *view = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(view), FALSE);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), signature, -1);
    gtk_widget_set_size_request(view, -1, 84);
    gtk_widget_set_name(view, "fg-mail-signature");
    atk_object_set_name(gtk_widget_get_accessible(view), "Signature");
    keep_text(view, id, "signature", signature);
    GtkWidget *holder = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(holder), "fg-row");
    gtk_box_pack_start(GTK_BOX(holder), view, TRUE, TRUE, 0);
    fg_card_add(g, holder);
    hint(g, "Added below every message you write with this account.");

    g = fg_group(body, "Sign-in");
    show_problem(g);
    GtkWidget *p = field(g, secret ? secret : "Password", "Only needed when you changed it at your provider.", "New password", &form.password, G_CALLBACK(password_now));
    if (needs && !busy) focus_later(p);
    if (busy) fg_row(g, "Signing in…", NULL, spinner());
    else fg_row(g, "Save the new password", "Mail tries it first.", button("Save", G_CALLBACK(password_now), NULL, needs ? "suggested-action" : NULL));
    if (url) fg_row(g, "Manage it at your provider", NULL, button("Open Page", G_CALLBACK(open_url), url, NULL));
    g_autofree char *servers = g_strcmp0(imap, smtp) ? g_strdup_printf("%s · %s", imap, smtp) : g_strdup(imap);
    fg_row(g, "Servers", servers, NULL);

    g = fg_group(body, NULL);
    fg_row(g, "Remove this account", "The mail stays with your provider.", button("Remove…", G_CALLBACK(remove_clicked), id, "destructive-action"));
}

/* ---- blocked senders ---- */

static char *blocked; /* one address a line, NULL until read */
static gboolean blocked_reading;

static void blocked_read(gboolean ok, const char *out, const char *err, const char *data) {
    (void)err; (void)data;
    blocked_reading = FALSE;
    g_free(blocked);
    blocked = g_strdup(ok ? out : "");
    if (fg_settings_page == MAIL && g_strcmp0(sub, "blocked") == 0) fg_refresh_later();
}

static void read_blocked(void) {
    if (blocked_reading) return;
    blocked_reading = TRUE;
    run(NULL, blocked_read, NULL, "blocked", NULL, NULL);
}

static void unblocked(gboolean ok, const char *out, const char *err, const char *data) {
    (void)out; (void)data;
    if (!ok) fg_error(err);
    read_blocked();
}
static void unblock(GtkButton *b, gpointer address) {
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
    run(NULL, unblocked, NULL, "unblock", address, NULL);
}

static void open_blocked(GtkButton *b, gpointer data) {
    (void)b; (void)data;
    g_clear_pointer(&blocked, g_free);
    open_sub("blocked");
}

static void blocked_page(GtkWidget *body) {
    fg_detail_header("Blocked Senders", back);
    GtkWidget *g = fg_group(body, NULL);
    if (!blocked) {
        read_blocked();
        return;
    }
    g_auto(GStrv) all = g_strsplit(blocked, "\n", -1);
    guint n = 0;
    for (int i = 0; all[i]; i++)
        if (*all[i]) {
            n++;
            fg_row(g, all[i], NULL, button("Unblock", G_CALLBACK(unblock), all[i], NULL));
        }
    if (!n) fg_row(g, "Nobody is blocked", "To block someone, open one of their messages in Mail and choose Block Sender in its menu.", NULL);
    else hint(g, "New mail from these addresses goes to Junk.");
}

/* ---- the page ---- */

static GtkWidget *bound_switch(const char *key) {
    GtkWidget *s = gtk_switch_new();
    g_settings_bind(mail, key, s, "active", G_SETTINGS_BIND_DEFAULT);
    return s;
}

static void number_chosen(GtkComboBox *box, gpointer key) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_int(mail, key, atoi(id));
}
static void string_chosen(GtkComboBox *box, gpointer key) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_string(mail, key, id);
}
static void scale_chosen(GtkComboBox *box, gpointer key) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_double(mail, key, g_ascii_strtod(id, NULL));
}

typedef struct { const char *id, *text; } Choice;

static GtkWidget *choices(const Choice *c, guint n, const char *now, GCallback chosen, const char *key) {
    GtkWidget *box = gtk_combo_box_text_new();
    for (guint i = 0; i < n; i++) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), c[i].id, c[i].text);
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), now)) { /* set by hand to something else */
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), now, now);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), now);
    }
    g_signal_connect(box, "changed", chosen, (gpointer)key);
    return box;
}

static GtkWidget *number_choices(const Choice *c, guint n, const char *key) {
    g_autofree char *now = g_strdup_printf("%d", g_settings_get_int(mail, key));
    return choices(c, n, now, G_CALLBACK(number_chosen), key);
}

static char *autostart_path(void) { return g_build_filename(g_get_user_config_dir(), "autostart", AUTOSTART, NULL); }

#ifdef STILLO_APP_PREFERENCES
static char *standalone_command(void) {
    /* Store the path of the download, never a temporary AppImage mount. */
    g_autofree char *binary = g_getenv("STILLO_PORTABLE_ROOT") ? g_strdup(g_getenv("APPIMAGE"))
                                                              : g_file_read_link("/proc/self/exe", NULL);
    if (!binary || !g_path_is_absolute(binary) || !g_file_test(binary, G_FILE_TEST_IS_EXECUTABLE)) return NULL;
    GString *cmd = g_string_new("\"");
    for (const char *p = binary; *p; p++) {
        if (strchr("\\\"`$", *p)) g_string_append_c(cmd, '\\');
        if (*p == '%') g_string_append_c(cmd, '%');
        g_string_append_c(cmd, *p);
    }
    g_string_append(cmd, "\" --background");
    return g_string_free(cmd, FALSE);
}
#endif

static gboolean autostart_toggled(GtkSwitch *s, gboolean on, gpointer data) {
    (void)data;
    g_autofree char *path = autostart_path(), *dir = g_path_get_dirname(path);
    g_autoptr(GError) e = NULL;
    if (!on) {
        if (!g_file_test(path, G_FILE_TEST_EXISTS) || g_unlink(path) == 0) return FALSE;
        fg_error("Could not remove Mail from startup.");
    } else {
        g_autoptr(GKeyFile) file = g_key_file_new();
        const char *group = "Desktop Entry";
        g_key_file_set_string(file, group, "Type", "Application");
        g_key_file_set_string(file, group, "Name", "Mail");
        g_key_file_set_string(file, group, "Icon", "org.stillo.Mail");
        g_key_file_set_boolean(file, group, "NoDisplay", TRUE);
#ifdef STILLO_APP_PREFERENCES
        g_autofree char *cmd = standalone_command();
        if (!cmd) {
            fg_error("Keep the Mail executable in a permanent location to start it at login.");
            gtk_switch_set_active(s, FALSE);
            return TRUE;
        }
        g_key_file_set_string(file, group, "Exec", cmd);
        g_key_file_set_string(file, group, "NotShowIn", "Stillo;");
#else
        g_key_file_set_string(file, group, "Exec", "stillo-mail --background");
        g_key_file_set_string(file, group, "OnlyShowIn", "Stillo;");
#endif
        g_mkdir_with_parents(dir, 0755);
        if (g_key_file_save_to_file(file, path, &e)) return FALSE;
        fg_error(e->message);
    }
    gtk_switch_set_active(s, !on);
    return TRUE;
}

#ifndef STILLO_APP_PREFERENCES
static void open_mail(GtkButton *b, gpointer data) {
    (void)b; (void)data;
    const char *argv[] = {"stillo-mail", NULL};
    g_autoptr(GError) e = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &e)) fg_error(e->message);
}

static void open_defaults(GtkButton *b, gpointer data) { (void)b; (void)data; fg_show_page(DEFAULT_APPS); }

#endif

static void account_rows(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Accounts");
    if (!fg_indexing()) {
        g_autoptr(GKeyFile) k = accounts();
        g_auto(GStrv) ids = g_key_file_get_groups(k, NULL);
        for (int i = 0; ids[i]; i++) {
            g_autofree char *email = get(k, ids[i], "email"), *label = get(k, ids[i], "label"), *trouble = get(k, ids[i], "problem"), *provider = get(k, ids[i], "provider");
            gboolean needs = g_key_file_get_boolean(k, ids[i], "needs-password", NULL);
            if (!*email) continue;
            const char *detail = needs ? "Sign in again: the provider did not accept the saved password." : *trouble ? trouble : *label ? email : NULL;
            GtkWidget *row = fg_icon_row(g, needs ? fg_tile("emblem-important-symbolic", "red") : logo(provider), *label ? label : email, detail,
                                         fg_chevron(), TRUE);
            g_signal_connect_data(row, "clicked", G_CALLBACK(open_clicked), g_strconcat("account:", ids[i], NULL), (GClosureNotify)(void (*)(void))g_free, 0);
        }
    }
    GtkWidget *row = fg_icon_row(g, fg_tile("list-add-symbolic", "active"), "Add Account…", "Gmail, iCloud, Yahoo, GMX, Proton and any other provider with IMAP.", NULL, TRUE);
    g_signal_connect_data(row, "clicked", G_CALLBACK(open_clicked), g_strdup("add"), (GClosureNotify)(void (*)(void))g_free, 0);
}

void fg_mail_page(GtkWidget *body) {
    if (!mail_settings()) return;
#ifndef STILLO_APP_PREFERENCES
    fg_subpages(MAIL, open_sub);
#endif
    fg_on_leave(leave);
    if (!fg_indexing()) {
        watch();
        if (sub && g_str_has_prefix(sub, "account:")) {
            g_autoptr(GKeyFile) k = accounts();
            if (!g_key_file_has_group(k, sub + strlen("account:"))) g_clear_pointer(&sub, g_free);
        }
        if (sub) {
            if (g_str_equal(sub, "add")) add_page(body);
            else if (g_str_has_prefix(sub, "add:")) sign_in_page(body, sub + 4);
            else if (g_str_has_prefix(sub, "account:")) account_page(body, sub + strlen("account:"));
            else blocked_page(body);
            return;
        }
    }
    account_rows(body);

    GtkWidget *g = fg_group(body, "Checking for Mail");
    fg_row(g, "Notify about new mail", "Choose sounds and banners in your desktop’s notification settings.", bound_switch("notifications"));
    fg_row(g, "Show the message in notifications", "Off: only that something arrived.", bound_switch("notification-preview"));
    fg_row(g, "Keep checking when the window is closed", NULL, bound_switch("background"));
    g_autofree char *path = autostart_path();
    GtkWidget *start = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(start), g_file_test(path, G_FILE_TEST_EXISTS));
    g_signal_connect(start, "state-set", G_CALLBACK(autostart_toggled), NULL);
    fg_row(g, "Start when you log in", "Mail checks in the background, without a window.", start);

    static const Choice images[] = {{"ask", "Ask"}, {"contacts", "From people you wrote to"}, {"always", "Always"}};
    static const Choice read[] = {{"0", "At once"}, {"2", "After 2 seconds"}, {"5", "After 5 seconds"}, {"-1", "Only by hand"}};
    static const Choice scales[] = {{"0.9", "Smaller"}, {"1.0", "Default"}, {"1.15", "Larger"}, {"1.3", "Largest"}};
    g = fg_group(body, "Reading");
    fg_row(g, "Mark as read", NULL, number_choices(read, G_N_ELEMENTS(read), "mark-read"));
    char scale[G_ASCII_DTOSTR_BUF_SIZE];
    double size = g_settings_get_double(mail, "text-scale");
    g_ascii_formatd(scale, sizeof scale, "%.2f", size);
    for (guint i = 0; i < G_N_ELEMENTS(scales); i++)
        if (ABS(g_ascii_strtod(scales[i].id, NULL) - size) < 0.04) g_strlcpy(scale, scales[i].id, sizeof scale);
    fg_row(g, "Text size", NULL, choices(scales, G_N_ELEMENTS(scales), scale, G_CALLBACK(scale_chosen), "text-scale"));

    static const Choice undo[] = {{"0", "Off"}, {"5", "5 seconds"}, {"10", "10 seconds"}, {"20", "20 seconds"}, {"30", "30 seconds"}, {"60", "1 minute"}};
    g = fg_group(body, "Writing");
    fg_row(g, "Undo Send", "How long a message waits, so that you can take it back.", number_choices(undo, G_N_ELEMENTS(undo), "undo-seconds"));
    fg_row(g, "Check spelling", NULL, bound_switch("spell-check"));
    fg_row(g, "Write plain text", "No bold text or links in new messages.", bound_switch("plain-text"));
    fg_row(g, "Sign messages", "With your OpenPGP or S/MIME key, so that people can check they are from you.", bound_switch("sign-messages"));
#ifndef STILLO_APP_PREFERENCES
    fg_row(g, "Email links in other apps", "Choose the app that opens them.", button("Default Apps", G_CALLBACK(open_defaults), NULL, NULL));
#endif

    g = fg_group(body, "Privacy and Safety");
    g_autofree char *pictures = g_settings_get_string(mail, "remote-images");
    fg_row(g, "Pictures from the internet", "Loading them tells the sender that and when you read a message.",
           choices(images, G_N_ELEMENTS(images), pictures, G_CALLBACK(string_chosen), "remote-images"));
    fg_row(g, "Warn about misleading links", "Asks first when a link leads somewhere other than it says.", bound_switch("confirm-links"));
    GtkWidget *row = fg_icon_row(g, NULL, "Blocked senders", "Their mail goes to Junk.", fg_chevron(), TRUE);
    g_signal_connect(row, "clicked", G_CALLBACK(open_blocked), NULL);

    static const Choice days[] = {{"30", "30 days"}, {"90", "90 days"}, {"365", "1 year"}, {"0", "Everything"}};
    g = fg_group(body, "Storage");
    fg_row(g, "Keep on this computer", "Older mail stays with your provider and loads when you scroll or search.", number_choices(days, G_N_ELEMENTS(days), "offline-days"));
#ifndef STILLO_APP_PREFERENCES
    fg_row(g, "Stillo Mail", NULL, button("Open Mail", G_CALLBACK(open_mail), NULL, NULL));
#endif
}
