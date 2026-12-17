/* Settings → Accounts.
 *
 * Online accounts (Google, Microsoft 365 and other GNOME Online Accounts) whose calendars fill the top bar's
 * calendar, served by stillo-calendar (src/calendar) over org.stillo.Calendar1. Sign-in is GNOME Online
 * Accounts' own browser flow, which keeps the tokens in the keyring; this page never handles them.
 *
 * GitHub accounts for git, SSH and gh, served by the GitHub Accounts plugin
 * (src/plugins/github-accounts) over org.stillo.GitHubAccounts1. Signing in is gh's browser flow; this page
 * shows its one-time code in a dialog. The plugin owns every file it changes; this page only asks it. */
#include "settings.h"

#define SERVICE "org.stillo.GitHubAccounts"
#define OBJECT "/org/stillo/GitHubAccounts"
#define API "org.stillo.GitHubAccounts1"

static GDBusConnection *bus;
static GtkWidget *code_dialog, *code_label, *code_open;
static char *code_url;

typedef struct {
    char *login;
    GtkWidget *name, *email, *key;
} Account;

static void account_free(gpointer data) {
    Account *a = data;
    g_free(a->login);
    g_free(a);
}

static void free_closure_data(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static void call_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) g_variant_unref(reply);
    if (error) {
        g_dbus_error_strip_remote_error(error);
        fg_error(error->message);
        g_error_free(error);
        fg_refresh_later();
    }
}

static void call(const char *method, GVariant *args) {
    g_dbus_connection_call(bus, SERVICE, OBJECT, API, method, args, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                           60000, NULL, call_done, NULL);
}

/* ---- The one-time code dialog ---- */

static void copy_and_open(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    const char *code = gtk_label_get_text(GTK_LABEL(code_label));
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), code, -1);
    GError *error = NULL;
    if (code_url && !gtk_show_uri_on_window(GTK_WINDOW(code_dialog), code_url, GDK_CURRENT_TIME, &error)) {
        fg_error(error->message);
        g_error_free(error);
    }
}

static void code_response(GtkDialog *dialog, int response, gpointer data) {
    (void)data;
    if (response != GTK_RESPONSE_NONE) call("CancelLogin", NULL);
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void code_destroyed(GtkWidget *widget, gpointer data) {
    (void)widget; (void)data;
    code_dialog = code_label = code_open = NULL;
}

static GtkWidget *centered(GtkWidget *w, const char *style) {
    if (GTK_IS_LABEL(w)) gtk_label_set_justify(GTK_LABEL(w), GTK_JUSTIFY_CENTER);
    gtk_widget_set_halign(w, GTK_ALIGN_CENTER);
    if (style) gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    return w;
}

static void show_code(gboolean running, const char *code, const char *url) {
    if (!running) {
        if (code_dialog) {
            g_signal_handlers_disconnect_by_func(code_dialog, code_response, NULL);
            gtk_widget_destroy(code_dialog);
        }
        return;
    }
    g_free(code_url);
    code_url = *url ? g_strdup(url) : NULL;
    if (!code_dialog) {
        if (!fg_settings_window) return;
        code_dialog = gtk_dialog_new_with_buttons("Add GitHub Account", fg_settings_window,
                                                  GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                  "Cancel", GTK_RESPONSE_CANCEL, NULL);
        gtk_window_set_default_size(GTK_WINDOW(code_dialog), 400, -1);
        gtk_window_set_resizable(GTK_WINDOW(code_dialog), FALSE);
        gtk_style_context_add_class(gtk_widget_get_style_context(code_dialog), "fg-login-dialog");
        GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(code_dialog));
        gtk_box_set_spacing(GTK_BOX(box), 10);
        gtk_container_set_border_width(GTK_CONTAINER(box), 22);
        gtk_box_pack_start(GTK_BOX(box), centered(gtk_image_new_from_icon_name("avatar-default-symbolic",
                                                                                GTK_ICON_SIZE_DIALOG), "fg-login-icon"),
                           FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), centered(gtk_label_new("Sign in to GitHub"), "fg-login-title"), FALSE, FALSE, 0);
        GtkWidget *hint = centered(gtk_label_new("Enter this one-time code on GitHub to sign in with your browser."),
                                   "fg-detail");
        gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(hint), 40);
        gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);
        code_label = centered(gtk_label_new(""), "fg-login-code");
        gtk_label_set_selectable(GTK_LABEL(code_label), TRUE);
        gtk_box_pack_start(GTK_BOX(box), code_label, FALSE, FALSE, 6);
        code_open = centered(gtk_button_new_with_label("Copy Code and Open GitHub"), "suggested-action");
        g_signal_connect(code_open, "clicked", G_CALLBACK(copy_and_open), NULL);
        gtk_box_pack_start(GTK_BOX(box), code_open, FALSE, FALSE, 0);
        GtkWidget *waiting = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *spinner = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spinner));
        gtk_box_pack_start(GTK_BOX(waiting), spinner, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(waiting), centered(gtk_label_new("Waiting for GitHub…"), "fg-detail"), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), centered(waiting, NULL), FALSE, FALSE, 4);
        g_signal_connect(code_dialog, "response", G_CALLBACK(code_response), NULL);
        g_signal_connect(code_dialog, "destroy", G_CALLBACK(code_destroyed), NULL);
        gtk_widget_show_all(code_dialog);
    }
    gtk_label_set_text(GTK_LABEL(code_label), *code ? code : "····-····");
    gtk_widget_set_sensitive(code_open, *code && code_url);
}

static void plugin_signal(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                          const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)data;
    if (g_str_equal(signal, "LoginChanged")) {
        gboolean running;
        const char *code, *url;
        g_variant_get(parameters, "(b&s&s)", &running, &code, &url);
        show_code(running, code, url);
    } else if (g_str_equal(signal, "LoginFinished")) {
        gboolean ok;
        const char *message;
        g_variant_get(parameters, "(b&s)", &ok, &message);
        show_code(FALSE, "", "");
        if (!ok && *message) fg_error(message);
    }
    if (fg_settings_page != ACCOUNTS) return;
    /* Do not rebuild under someone typing a name, an email or a list of repositories; the next change or
     * visit picks it up. */
    GtkWidget *focus = fg_settings_window ? gtk_window_get_focus(fg_settings_window) : NULL;
    if (!(focus && GTK_IS_ENTRY(focus) && gtk_widget_has_focus(focus))) fg_refresh_later();
}

static void plugins_changed(GDBusConnection *connection, const char *sender, const char *path,
                            const char *interface, const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal; (void)parameters; (void)data;
    if (fg_settings_page == ACCOUNTS) fg_refresh_later();
}

/* ---- Page ---- */

static void use_account(GtkButton *button, gpointer data) {
    (void)button;
    call("Switch", g_variant_new("(s)", (const char *)data));
}

static void save_account(Account *a) {
    const char *key = gtk_combo_box_get_active_id(GTK_COMBO_BOX(a->key));
    call("Update", g_variant_new("(ssss)", a->login, gtk_entry_get_text(GTK_ENTRY(a->name)),
                                 gtk_entry_get_text(GTK_ENTRY(a->email)), key ? key : ""));
}

static gboolean entry_left(GtkWidget *entry, GdkEvent *event, gpointer data) {
    (void)event;
    const char *saved = g_object_get_data(G_OBJECT(entry), "fg-saved");
    if (g_strcmp0(saved, gtk_entry_get_text(GTK_ENTRY(entry))) != 0) {
        g_object_set_data_full(G_OBJECT(entry), "fg-saved", g_strdup(gtk_entry_get_text(GTK_ENTRY(entry))), g_free);
        save_account(data);
    }
    return FALSE;
}

static void entry_activated(GtkEntry *entry, gpointer data) {
    entry_left(GTK_WIDGET(entry), NULL, data);
}

static void key_changed(GtkComboBox *combo, gpointer data) {
    (void)combo;
    save_account(data);
}

static void sign_out_answer(GtkDialog *dialog, int response, gpointer data) {
    if (response == GTK_RESPONSE_ACCEPT) call("Remove", g_variant_new("(s)", (const char *)data));
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void sign_out(GtkButton *button, gpointer data) {
    (void)button;
    GtkWidget *dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Sign out of %s?",
                                               (const char *)data);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
        "gh forgets this account's sign-in on this computer. You can add it again with your browser.");
    gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *yes = gtk_dialog_add_button(GTK_DIALOG(dialog), "Sign Out", GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(yes), "destructive-action");
    g_signal_connect_data(dialog, "response", G_CALLBACK(sign_out_answer), g_strdup(data), free_closure_data, 0);
    gtk_widget_show(dialog);
}

static void add_account(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    call("Add", NULL);
}

static gboolean set_managed(GtkSwitch *widget, gboolean value, gpointer data) {
    (void)widget; (void)data;
    call("SetManaged", g_variant_new("(b)", value));
    return FALSE;
}

static gboolean set_browser_switch(GtkSwitch *widget, gboolean value, gpointer data) {
    (void)widget; (void)data;
    call("SetBrowserSwitch", g_variant_new("(b)", value));
    return FALSE;
}

static void enable_plugin(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    g_dbus_connection_call(bus, "org.stillo.Plugins", "/org/stillo/Plugins", "org.stillo.Plugins1", "SetEnabled",
                           g_variant_new("(sb)", SERVICE, TRUE), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL,
                           call_done, NULL);
}

static GtkWidget *entry_for(Account *a, const char *text, const char *placeholder) {
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), text);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 26);
    g_object_set_data(G_OBJECT(entry), "fg-account", a);
    g_object_set_data_full(G_OBJECT(entry), "fg-saved", g_strdup(text), g_free);
    g_signal_connect(entry, "focus-out-event", G_CALLBACK(entry_left), a);
    g_signal_connect(entry, "activate", G_CALLBACK(entry_activated), a);
    return entry;
}

static GtkWidget *key_chooser(Account *a, const char *current, GVariant *keys) {
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "", "Any key SSH finds");
    gboolean listed = !*current;
    GVariantIter iter;
    const char *path;
    if (keys) {
        g_variant_iter_init(&iter, keys);
        while (g_variant_iter_next(&iter, "&s", &path)) {
            g_autofree char *base = g_path_get_basename(path);
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), path, base);
            listed = listed || g_str_equal(path, current);
        }
    }
    if (!listed) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), current, current);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current);
    g_signal_connect(combo, "changed", G_CALLBACK(key_changed), a);
    return combo;
}

/* ---- Colour: tints the GitHub mark in the top bar while this account is active ---- */

/* The same colours, in the same order, as COLORS in the plugin. */
static const char *const palette[] = {"#0A84FF", "#FF9F0A", "#30D158", "#BF5AF2", "#FF375F",
                                      "#40C8E0", "#FFD60A", "#FF453A", "#8E8E93", NULL};
static const char *const palette_names[] = {"Blue", "Orange", "Green", "Purple", "Pink",
                                            "Teal", "Yellow", "Red", "Graphite", NULL};

static gboolean draw_dot(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    GdkRGBA rgba;
    if (!gdk_rgba_parse(&rgba, g_object_get_data(G_OBJECT(widget), "color"))) return FALSE;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    double r = MIN(w, h) / 2.0;
    gdk_cairo_set_source_rgba(cr, &rgba);
    if (g_object_get_data(G_OBJECT(widget), "chosen")) {
        cairo_set_line_width(cr, 2.0);
        cairo_arc(cr, w / 2, h / 2, r - 1.0, 0, 2 * G_PI);
        cairo_stroke(cr);
        r -= 4.0;
    } else {
        r -= 2.0;
    }
    cairo_arc(cr, w / 2, h / 2, r, 0, 2 * G_PI);
    cairo_fill(cr);
    return FALSE;
}

static void mark_chosen(GtkWidget *row, const char *color) {
    GList *buttons = gtk_container_get_children(GTK_CONTAINER(row));
    for (GList *b = buttons; b; b = b->next) {
        GtkWidget *dot = gtk_bin_get_child(GTK_BIN(b->data));
        gboolean chosen = g_ascii_strcasecmp(g_object_get_data(G_OBJECT(dot), "color"), color) == 0;
        g_object_set_data(G_OBJECT(dot), "chosen", GINT_TO_POINTER(chosen));
        gtk_widget_queue_draw(dot);
    }
    g_list_free(buttons);
}

static void color_clicked(GtkButton *button, gpointer data) {
    Account *a = data;
    const char *color = g_object_get_data(G_OBJECT(gtk_bin_get_child(GTK_BIN(button))), "color");
    mark_chosen(gtk_widget_get_parent(GTK_WIDGET(button)), color);
    call("SetColor", g_variant_new("(ss)", a->login, color));
}

static GtkWidget *color_chooser(Account *a, const char *current) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    for (int i = 0; palette[i]; i++) {
        GtkWidget *button = gtk_button_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-account-color");
        gtk_widget_set_tooltip_text(button, palette_names[i]);
        atk_object_set_name(gtk_widget_get_accessible(button), palette_names[i]);
        GtkWidget *dot = gtk_drawing_area_new();
        gtk_widget_set_size_request(dot, 22, 22);
        g_object_set_data(G_OBJECT(dot), "color", (gpointer)palette[i]);
        g_signal_connect(dot, "draw", G_CALLBACK(draw_dot), NULL);
        gtk_container_add(GTK_CONTAINER(button), dot);
        g_signal_connect(button, "clicked", G_CALLBACK(color_clicked), a);
        gtk_box_pack_start(GTK_BOX(row), button, FALSE, FALSE, 0);
    }
    if (current && *current) mark_chosen(row, current);
    return row;
}

/* ---- Signing key: user.signingkey (and gpg.format) while this account is active ---- */

static void signing_changed(GtkComboBox *combo, gpointer data) {
    Account *a = data;
    const char *key = gtk_combo_box_get_active_id(combo);
    call("SetSigningKey", g_variant_new("(ss)", a->login, key ? key : ""));
}

static GtkWidget *signing_chooser(Account *a, const char *current, GVariant *choices) {
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "", "Your usual key");
    gboolean listed = !current || !*current;
    if (choices) {
        GVariantIter iter;
        const char *value, *label;
        g_variant_iter_init(&iter, choices);
        while (g_variant_iter_next(&iter, "(&s&s)", &value, &label)) {
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), value, label);
            listed = listed || g_str_equal(value, current);
        }
    }
    if (!listed) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), current, current);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current ? current : "");
    g_signal_connect(combo, "changed", G_CALLBACK(signing_changed), a);
    return combo;
}

static void show_pending_login(void) {
    GVariant *login = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetLogin", NULL,
        G_VARIANT_TYPE("(bss)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL);
    if (!login) return;
    gboolean running;
    const char *code, *url;
    g_variant_get(login, "(b&s&s)", &running, &code, &url);
    if (running) show_code(TRUE, code, url);
    g_variant_unref(login);
}

/* ---- Online accounts and calendars ---- */

#define CAL_SERVICE "org.stillo.Calendar"
#define CAL_OBJECT "/org/stillo/Calendar"
#define CAL_API "org.stillo.Calendar1"

static GSettings *calendar_prefs; /* org.stillo.desktop, when it has calendar-reminder-minutes */

static void cal_call(const char *method, GVariant *args) {
    g_dbus_connection_call(bus, CAL_SERVICE, CAL_OBJECT, CAL_API, method, args, NULL, G_DBUS_CALL_FLAGS_NONE,
                           20000, NULL, call_done, NULL);
}

static void calendar_signal(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                            const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal; (void)parameters; (void)data;
    if (fg_settings_page != ACCOUNTS) return;
    /* Leave an open reminder menu alone; the next visit shows the change. */
    GtkWidget *focus = fg_settings_window ? gtk_window_get_focus(fg_settings_window) : NULL;
    if (!(focus && GTK_IS_ENTRY(focus) && g_object_get_data(G_OBJECT(focus), "fg-account"))) fg_refresh_later();
}

static void add_online(GtkButton *button, gpointer data) {
    (void)button;
    cal_call("AddAccount", g_variant_new("(s)", (const char *)data));
}

static void sign_in_again(GtkButton *button, gpointer data) {
    (void)button;
    cal_call("SignInAgain", g_variant_new("(s)", (const char *)data));
}

static gboolean set_calendar(GtkSwitch *widget, gboolean value, gpointer data) {
    (void)widget;
    cal_call("SetCalendarEnabled", g_variant_new("(sb)", (const char *)data, value));
    return FALSE;
}

static void remove_answer(GtkDialog *dialog, int response, gpointer data) {
    if (response == GTK_RESPONSE_ACCEPT) cal_call("RemoveAccount", g_variant_new("(s)", (const char *)data));
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void remove_online(GtkButton *button, gpointer data) {
    const char *identity = g_object_get_data(G_OBJECT(button), "fg-identity");
    GtkWidget *dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Remove %s?", identity);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
        "This computer forgets the sign-in, and its calendars leave the top bar. Nothing is deleted from the "
        "account itself. Other apps that use GNOME Online Accounts lose it too.");
    gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *yes = gtk_dialog_add_button(GTK_DIALOG(dialog), "Remove", GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(yes), "destructive-action");
    g_signal_connect_data(dialog, "response", G_CALLBACK(remove_answer), g_strdup(data), free_closure_data, 0);
    gtk_widget_show(dialog);
}

static void reminder_changed(GtkComboBox *combo, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(combo);
    if (id && calendar_prefs) g_settings_set_int(calendar_prefs, "calendar-reminder-minutes", atoi(id));
}

static const char *provider_label(const char *kind, const char *name) {
    if (g_str_equal(kind, "google")) return "Google";
    if (g_str_equal(kind, "ms_graph")) return "Microsoft 365";
    return name;
}

static const char *provider_icon(const char *kind) {
    if (g_str_equal(kind, "google")) return "goa-account-google";
    if (g_str_equal(kind, "ms_graph")) return "goa-account-microsoft";
    return "avatar-default-symbolic";
}

static GtkWidget *small_button(const char *icon, const char *tip) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(b), tip);
    return b;
}

static void online_accounts_section(GtkWidget *body, gboolean indexing) {
    static gboolean subscribed;
    if (!subscribed) {
        subscribed = TRUE;
        g_dbus_connection_signal_subscribe(bus, CAL_SERVICE, CAL_API, "AccountsChanged", CAL_OBJECT, NULL,
                                           G_DBUS_SIGNAL_FLAGS_NONE, calendar_signal, NULL, NULL);
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "calendar-reminder-minutes"))
            calendar_prefs = g_settings_new("org.stillo.desktop");
        if (schema) g_settings_schema_unref(schema);
    }
    GtkWidget *group = fg_group(body, "Online Accounts");
    /* Starts stillo-calendar when it is installed but not yet running. */
    GVariant *reply = g_dbus_connection_call_sync(bus, CAL_SERVICE, CAL_OBJECT, CAL_API, "GetAccounts", NULL,
        G_VARIANT_TYPE("(a(ssssbbbs))"), indexing ? G_DBUS_CALL_FLAGS_NO_AUTO_START : G_DBUS_CALL_FLAGS_NONE,
        indexing ? 300 : 3000, NULL, NULL);
    if (!reply) {
        fg_row(group, "Calendar sync is not installed",
               "Install the stillo-calendar package to add Google and Microsoft accounts and see their events in "
               "the top bar's calendar. It uses GNOME Online Accounts for signing in.", NULL);
        return;
    }
    GVariant *providers = g_dbus_connection_call_sync(bus, CAL_SERVICE, CAL_OBJECT, CAL_API, "GetProviders", NULL,
        G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    GVariant *list = g_variant_get_child_value(reply, 0);
    GVariantIter iter;
    const char *id, *kind, *name, *identity, *status;
    gboolean calendar, enabled, attention;
    g_variant_iter_init(&iter, list);
    while (g_variant_iter_next(&iter, "(&s&s&s&sbbb&s)", &id, &kind, &name, &identity, &calendar, &enabled,
                               &attention, &status)) {
        GtkWidget *icon = gtk_image_new_from_icon_name(provider_icon(kind), GTK_ICON_SIZE_DND);
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 32);
        GtkWidget *trailing = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        g_autofree char *detail = NULL;
        if (attention) {
            detail = g_strdup_printf("%s · Sign in again to keep its calendar up to date", provider_label(kind, name));
            GtkWidget *again = gtk_button_new_with_label("Sign In…");
            gtk_style_context_add_class(gtk_widget_get_style_context(again), "suggested-action");
            gtk_widget_set_valign(again, GTK_ALIGN_CENTER);
            g_signal_connect_data(again, "clicked", G_CALLBACK(sign_in_again), g_strdup(id), free_closure_data, 0);
            gtk_box_pack_start(GTK_BOX(trailing), again, FALSE, FALSE, 0);
        } else if (!calendar) {
            detail = g_strdup_printf("%s · No calendar Stillo can read", provider_label(kind, name));
        } else if (!enabled) {
            detail = g_strdup_printf("%s · Calendar off", provider_label(kind, name));
        } else if (*status == '!') {
            detail = g_strdup_printf("%s · %s", provider_label(kind, name), status + 1);
        } else if (*status && *status != '.' && g_ascii_isdigit(*status)) {
            long n = atol(status);
            detail = g_strdup_printf("%s · Calendar on, %ld event%s synced", provider_label(kind, name), n, n == 1 ? "" : "s");
        } else {
            detail = g_strdup_printf("%s · Reading the calendar…", provider_label(kind, name));
        }
        if (calendar) {
            GtkWidget *toggle = gtk_switch_new();
            gtk_switch_set_active(GTK_SWITCH(toggle), enabled);
            gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
            g_autofree char *spoken = g_strdup_printf("Calendar of %s", identity);
            atk_object_set_name(gtk_widget_get_accessible(toggle), spoken);
            gtk_widget_set_tooltip_text(toggle, "Show this account's events in the top bar");
            g_signal_connect_data(toggle, "state-set", G_CALLBACK(set_calendar), g_strdup(id), free_closure_data, 0);
            gtk_box_pack_start(GTK_BOX(trailing), toggle, FALSE, FALSE, 0);
        }
        g_autofree char *remove_tip = g_strdup_printf("Remove %s", identity);
        GtkWidget *remove = small_button("user-trash-symbolic", remove_tip);
        gtk_button_set_relief(GTK_BUTTON(remove), GTK_RELIEF_NONE);
        g_object_set_data_full(G_OBJECT(remove), "fg-identity", g_strdup(identity), g_free);
        g_signal_connect_data(remove, "clicked", G_CALLBACK(remove_online), g_strdup(id), free_closure_data, 0);
        gtk_box_pack_start(GTK_BOX(trailing), remove, FALSE, FALSE, 0);
        fg_icon_row(group, icon, *identity ? identity : name, detail, trailing, FALSE);
    }
    gboolean any_provider = FALSE;
    GtkWidget *adds = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    if (providers) {
        GVariant *names = g_variant_get_child_value(providers, 0);
        g_variant_iter_init(&iter, names);
        const char *p;
        while (g_variant_iter_next(&iter, "&s", &p)) {
            GtkWidget *b = gtk_button_new_with_label(g_str_equal(p, "google") ? "Google…" : "Microsoft…");
            g_autofree char *spoken = g_strdup_printf("Add %s account", g_str_equal(p, "google") ? "Google" : "Microsoft");
            atk_object_set_name(gtk_widget_get_accessible(b), spoken);
            g_signal_connect_data(b, "clicked", G_CALLBACK(add_online), g_strdup(p), free_closure_data, 0);
            gtk_box_pack_start(GTK_BOX(adds), b, FALSE, FALSE, 0);
            any_provider = TRUE;
        }
        g_variant_unref(names);
        g_variant_unref(providers);
    }
    if (any_provider)
        fg_row(group, "Add an account",
               "Sign in with your browser. GNOME Online Accounts keeps the sign-in in your keyring.", adds);
    else {
        gtk_widget_destroy(adds);
        fg_row(group, "GNOME Online Accounts is not available",
               "Install gnome-online-accounts to sign in to Google and Microsoft.", NULL);
    }
    g_variant_unref(list);
    g_variant_unref(reply);

    GtkWidget *cal = fg_group(body, "Calendar");
    GtkWidget *combo = gtk_combo_box_text_new();
    static const char *const choices[][2] = {{"-1", "Off"}, {"0", "When it starts"}, {"5", "5 minutes before"},
        {"10", "10 minutes before"}, {"15", "15 minutes before"}, {"30", "30 minutes before"},
        {"60", "1 hour before"}, {"120", "2 hours before"}, {"1440", "1 day before"}};
    int current = calendar_prefs ? g_settings_get_int(calendar_prefs, "calendar-reminder-minutes") : 10;
    g_autofree char *current_id = g_strdup_printf("%d", current);
    gboolean listed = FALSE;
    for (gsize i = 0; i < G_N_ELEMENTS(choices); i++) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), choices[i][0], choices[i][1]);
        listed = listed || g_str_equal(choices[i][0], current_id);
    }
    if (!listed) {
        g_autofree char *other = g_strdup_printf("%d minutes before", current);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), current_id, other);
    }
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current_id);
    gtk_widget_set_sensitive(combo, calendar_prefs != NULL);
    g_signal_connect(combo, "changed", G_CALLBACK(reminder_changed), NULL);
    fg_row(cal, "Event reminders",
           "A notification before each event of the calendars above. All-day events get none.", combo);
}

void fg_accounts_page(GtkWidget *body, gboolean indexing) {
    if (!bus) {
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (!bus) return;
        g_dbus_connection_signal_subscribe(bus, SERVICE, API, NULL, OBJECT, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                           plugin_signal, NULL, NULL);
        g_dbus_connection_signal_subscribe(bus, "org.stillo.Plugins", "org.stillo.Plugins1", "Changed",
                                           "/org/stillo/Plugins", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                           plugins_changed, NULL, NULL);
    }
    online_accounts_section(body, indexing);
    GtkWidget *group = fg_group(body, "GitHub");
    GVariant *reply = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetAccounts", NULL,
        G_VARIANT_TYPE("(a(ssssb))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    if (!reply) {
        GtkWidget *on = gtk_button_new_with_label("Turn On");
        g_signal_connect(on, "clicked", G_CALLBACK(enable_plugin), NULL);
        fg_row(group, "GitHub accounts are off",
               "Turn on the GitHub Accounts plugin to sign in with your browser and switch accounts from the "
               "GitHub icon in the top bar. It needs the GitHub CLI (gh).", on);
        return;
    }
    GVariant *keys_reply = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "SshKeys", NULL,
        G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    GVariant *keys = keys_reply ? g_variant_get_child_value(keys_reply, 0) : NULL;
    GVariant *accounts = g_variant_get_child_value(reply, 0);
    GVariant *colors_reply = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetColors", NULL,
        G_VARIANT_TYPE("(a{ss})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    GVariant *colors = colors_reply ? g_variant_get_child_value(colors_reply, 0) : NULL;
    GVariant *signing_reply = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetSigningKeys", NULL,
        G_VARIANT_TYPE("(a{ss})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    GVariant *signing = signing_reply ? g_variant_get_child_value(signing_reply, 0) : NULL;
    /* Listing GPG keys can be slow, so the off-screen search index skips it. */
    GVariant *choices_reply = signing && !indexing ? g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API,
        "SigningKeys", NULL, G_VARIANT_TYPE("(a(ss))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 6000, NULL, NULL) : NULL;
    GVariant *choices = choices_reply ? g_variant_get_child_value(choices_reply, 0) : NULL;
    GVariantIter iter;
    const char *login, *name, *email, *key;
    gboolean active;

    g_variant_iter_init(&iter, accounts);
    while (g_variant_iter_next(&iter, "(&s&s&s&sb)", &login, &name, &email, &key, &active)) {
        GtkWidget *control;
        if (active) {
            control = gtk_label_new("Active");
            gtk_style_context_add_class(gtk_widget_get_style_context(control), "fg-account-active");
        } else {
            control = gtk_button_new_with_label("Use");
            g_object_set_data_full(G_OBJECT(control), "login", g_strdup(login), g_free);
            g_signal_connect(control, "clicked", G_CALLBACK(use_account), g_object_get_data(G_OBJECT(control), "login"));
        }
        g_autofree char *detail = *email ? g_strdup_printf("%s · %s", *name ? name : login, email)
                                         : g_strdup("Reading the name and email from GitHub…");
        fg_row(group, login, detail, control);
    }
    GtkWidget *add = gtk_button_new_with_label("Add GitHub Account…");
    gtk_style_context_add_class(gtk_widget_get_style_context(add), "suggested-action");
    g_signal_connect(add, "clicked", G_CALLBACK(add_account), NULL);
    fg_row(group, "Add an account", "Sign in with your browser. No token to copy.", add);

    g_variant_iter_init(&iter, accounts);
    while (g_variant_iter_next(&iter, "(&s&s&s&sb)", &login, &name, &email, &key, &active)) {
        GtkWidget *card = fg_group(body, login);
        Account *a = g_new0(Account, 1);
        a->login = g_strdup(login);
        g_object_set_data_full(G_OBJECT(card), "fg-account", a, account_free);
        a->name = entry_for(a, name, "Your Name");
        a->email = entry_for(a, email, "you@example.com");
        a->key = key_chooser(a, key, keys);
        fg_row(card, "Name", "user.name for commits while this account is active.", a->name);
        fg_row(card, "Email", "user.email for commits while this account is active.", a->email);
        fg_row(card, "SSH key", "Used for git@github.com while this account is active.", a->key);
        if (signing) {
            const char *signing_key = "";
            g_variant_lookup(signing, login, "&s", &signing_key);
            fg_row(card, "Signing key",
                   "user.signingkey for signed commits while this account is active. Your usual key is the one "
                   "you had before the first switch.", signing_chooser(a, signing_key, choices));
        }
        if (colors) {
            const char *color = NULL;
            g_variant_lookup(colors, login, "&s", &color);
            fg_row(card, "Colour", "The GitHub icon in the top bar takes this colour while this account is active.",
                   color_chooser(a, color));
        }
        GtkWidget *out = gtk_button_new_with_label("Sign Out…");
        gtk_style_context_add_class(gtk_widget_get_style_context(out), "destructive-action");
        g_signal_connect_data(out, "clicked", G_CALLBACK(sign_out), g_strdup(login), free_closure_data, 0);
        fg_row(card, "Sign out", NULL, out);
    }

    GtkWidget *how = fg_group(body, "Git and SSH");
    GVariant *managed = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetManaged", NULL,
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    GtkWidget *toggle = gtk_switch_new();
    gboolean on = TRUE;
    if (managed) {
        g_variant_get(managed, "(b)", &on);
        g_variant_unref(managed);
    }
    gtk_switch_set_active(GTK_SWITCH(toggle), on);
    g_signal_connect(toggle, "state-set", G_CALLBACK(set_managed), NULL);
    fg_row(how, "Use the active account everywhere",
           "A switch writes the account's name, email and signing key into ~/.gitconfig, and one include line "
           "there (and, once an account has an SSH key, in ~/.ssh/config) sets HTTPS sign-in and the github.com "
           "SSH key. Turn off to put back your previous name, email and signing key and remove both lines.", toggle);

    GtkWidget *web = fg_group(body, "Browser");
    GVariant *browser = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "GetBrowserSwitch", NULL,
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, NULL, NULL);
    if (browser) { /* a plugin from before this setting has no such method: leave the row out */
        gboolean follow = FALSE;
        g_variant_get(browser, "(b)", &follow);
        g_variant_unref(browser);
        GtkWidget *follows = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(follows), follow);
        g_signal_connect(follows, "state-set", G_CALLBACK(set_browser_switch), NULL);
        fg_row(web, "Switch github.com too",
               "Adds the GitHub Accounts extension to Chromium, Chrome, Brave and Edge (asks for your password), so "
               "github.com follows the account you pick, through GitHub's own account switcher. Turn off to remove "
               "it again. Firefox: see /usr/share/stillo/browser/github-accounts.", follows);
    }

    /* The plugin's own settings (notifications and the desktop widget), declared in its manifest and grouped
     * there; the browser switch already has its row above. */
    static const char *const shown_above[] = {"browser-switch", NULL};
    fg_plugin_settings(body, "org.stillo.GitHubAccounts", shown_above);

    g_variant_unref(accounts);
    g_variant_unref(reply);
    if (keys) g_variant_unref(keys);
    if (keys_reply) g_variant_unref(keys_reply);
    if (colors) g_variant_unref(colors);
    if (signing) g_variant_unref(signing);
    if (signing_reply) g_variant_unref(signing_reply);
    if (choices) g_variant_unref(choices);
    if (choices_reply) g_variant_unref(choices_reply);
    if (colors_reply) g_variant_unref(colors_reply);
    if (!indexing && fg_settings_page == ACCOUNTS) show_pending_login();
}
