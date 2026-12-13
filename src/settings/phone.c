/* Settings > Phone: pair phones and choose what each one shares, through Valent (src/shell/phone.h). The
 * page lists paired phones, pairing requests and phones nearby; a phone's Details subpage holds its
 * battery, the things to send it, and switches for notifications, clipboard sync, files and the rest,
 * which are Valent's own per-device plugin settings. Without Valent the page says how to get it. */
#include "settings.h"
#include "phone.h"

static char *shown_id;   /* the phone whose Details subpage is shown, or NULL for the list */
static char *chooser_id; /* the phone a file chooser sends to */
static gboolean asked_start;

static void phones_changed(gpointer data) {
    (void)data;
    if (fg_settings_page == PHONE)
        fg_refresh_later();
}

static const FgPhone *phone_of(GtkWidget *widget) {
    return fg_phone_find(g_object_get_data(G_OBJECT(widget), "fg-phone"));
}

static void tag(GtkWidget *widget, const FgPhone *phone) {
    g_object_set_data_full(G_OBJECT(widget), "fg-phone", g_strdup(phone->id), g_free);
}

static void back_to_list(void) {
    g_clear_pointer(&shown_id, g_free);
}

static void open_details(GtkButton *button, gpointer data) {
    (void)data;
    const FgPhone *phone = phone_of(GTK_WIDGET(button));
    if (!phone)
        return;
    g_free(shown_id);
    shown_id = g_strdup(phone->id);
    fg_rebuild();
}

static void press(GtkButton *button, gpointer action) {
    const FgPhone *phone = phone_of(GTK_WIDGET(button));
    if (!phone)
        return;
    fg_phone_activate(phone, action, NULL);
    if (g_str_equal(action, "pair") || g_str_equal(action, "unpair"))
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE); /* the refresh shows the outcome */
}

static void chooser_response(GtkNativeDialog *dialog, int response, gpointer data) {
    (void)data;
    const FgPhone *phone = fg_phone_find(chooser_id);
    if (response == GTK_RESPONSE_ACCEPT && phone) {
        GSList *uris = gtk_file_chooser_get_uris(GTK_FILE_CHOOSER(dialog));
        GPtrArray *list = g_ptr_array_new();
        for (GSList *u = uris; u; u = u->next)
            g_ptr_array_add(list, u->data);
        g_ptr_array_add(list, NULL);
        fg_phone_send_uris(phone, (const char *const *)list->pdata);
        g_ptr_array_free(list, TRUE);
        g_slist_free_full(uris, g_free);
    }
    g_object_unref(dialog);
}

static void send_files(GtkButton *button, gpointer data) {
    (void)data;
    const FgPhone *phone = phone_of(GTK_WIDGET(button));
    if (!phone)
        return;
    g_free(chooser_id);
    chooser_id = g_strdup(phone->id);
    g_autofree char *title = g_strdup_printf("Send Files to %s", phone->name);
    GtkFileChooserNative *dialog = gtk_file_chooser_native_new(title, fg_settings_window, GTK_FILE_CHOOSER_ACTION_OPEN,
                                                               "_Send", "_Cancel");
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(chooser_response), NULL);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dialog));
}

static void forget(GtkButton *button, gpointer data) {
    (void)data;
    const FgPhone *phone = phone_of(GTK_WIDGET(button));
    if (!phone)
        return;
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_OTHER, GTK_BUTTONS_NONE,
                                            "Unpair %s?", phone->name);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask),
                                             "It has to be paired again before it can connect.");
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Unpair", GTK_RESPONSE_ACCEPT, NULL);
    gtk_style_context_add_class(
        gtk_widget_get_style_context(gtk_dialog_get_widget_for_response(GTK_DIALOG(ask), GTK_RESPONSE_ACCEPT)),
        "destructive-action");
    gboolean yes = gtk_dialog_run(GTK_DIALOG(ask)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(ask);
    phone = phone_of(GTK_WIDGET(button)); /* the list may have changed while the dialog was open */
    if (!yes || !phone)
        return;
    fg_phone_activate(phone, "unpair", NULL);
    back_to_list();
    fg_refresh_later();
}

static GtkWidget *button(const char *label, const FgPhone *phone, GCallback clicked, gpointer data) {
    GtkWidget *b = gtk_button_new_with_label(label);
    tag(b, phone);
    g_signal_connect(b, "clicked", clicked, data);
    return b;
}

/* A switch bound to one of Valent's per-device keys. */
static void feature(GtkWidget *group, const FgPhone *phone, const char *module, gboolean common, const char *key,
                    const char *title, const char *detail) {
    GSettings *settings = fg_phone_plugin_settings(phone, module, common);
    if (!settings)
        return;
    GtkWidget *sw = gtk_switch_new();
    g_settings_bind(settings, key, sw, "active", G_SETTINGS_BIND_DEFAULT);
    g_object_set_data_full(G_OBJECT(sw), "fg-settings", settings, g_object_unref);
    fg_row(group, title, detail, sw);
}

/* Clipboard sync is two of Valent's keys: send what is copied here, and take what is copied there. */
static gboolean clipboard_set(GtkSwitch *sw, gboolean on, gpointer data) {
    GSettings *settings = data;
    g_settings_set_boolean(settings, "auto-push", on);
    g_settings_set_boolean(settings, "auto-pull", on);
    gtk_switch_set_state(sw, on);
    return TRUE;
}

static void clipboard_feature(GtkWidget *group, const FgPhone *phone) {
    GSettings *settings = fg_phone_plugin_settings(phone, "clipboard", FALSE);
    if (!settings)
        return;
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), g_settings_get_boolean(settings, "auto-push") &&
                                              g_settings_get_boolean(settings, "auto-pull"));
    g_signal_connect(sw, "state-set", G_CALLBACK(clipboard_set), settings);
    g_object_set_data_full(G_OBJECT(sw), "fg-settings", settings, g_object_unref);
    fg_row(group, "Clipboard sync", "Copy on one device and paste on the other", sw);
}

static void details(GtkWidget *body, const FgPhone *phone) {
    fg_detail_header(phone->name, back_to_list);
    gboolean connected = phone->state & FG_PHONE_CONNECTED;
    GtkWidget *card = fg_group(body, "Status");
    fg_icon_row(card, fg_tile(fg_phone_icon(phone), connected ? "active" : NULL),
                connected ? "Connected" : "Not connected",
                connected ? NULL : "Open KDE Connect on the phone, on the same network as this computer.", NULL, FALSE);
    g_autofree char *battery = fg_phone_battery_text(phone);
    if (battery)
        fg_row(card, "Battery", NULL, gtk_label_new(battery));

    if (connected) {
        card = fg_group(body, "Send");
        if (fg_phone_can(phone, "share.uris"))
            fg_row(card, "Files", "Send documents, photos or anything else",
                   button("Send Files…", phone, G_CALLBACK(send_files), NULL));
        if (fg_phone_can(phone, "clipboard.push"))
            fg_row(card, "Clipboard", "Send what is copied on this computer now",
                   button("Send", phone, G_CALLBACK(press), "clipboard.push"));
        if (fg_phone_can(phone, "findmyphone.ring"))
            fg_row(card, "Find my phone", "Ring it at full volume, even when it is silenced",
                   button("Ring", phone, G_CALLBACK(press), "findmyphone.ring"));
    }

    card = fg_group(body, "Features");
    feature(card, phone, "notification", TRUE, "enabled", "Notifications",
            "Show the phone's notifications in the notification center");
    feature(card, phone, "notification", FALSE, "forward-notifications", "Send notifications to the phone",
            "Show this computer's notifications on the phone");
    clipboard_feature(card, phone);
    feature(card, phone, "share", TRUE, "enabled", "Files and links", "Receive files and links from the phone in Downloads");
    feature(card, phone, "battery", TRUE, "enabled", "Battery", "Show the phone's battery level");
    feature(card, phone, "battery", FALSE, "low-notification", "Low battery warning",
            "Notify when the phone's battery runs low");
    feature(card, phone, "findmyphone", TRUE, "enabled", "Find my phone", "Ring the phone from this computer");

    card = fg_group(body, "Pairing");
    GtkWidget *unpair = button("Unpair…", phone, G_CALLBACK(forget), NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(unpair), "destructive-action");
    fg_row(card, "Unpair this phone", "Stop sharing with it until it is paired again", unpair);
}

static void name_commit(GtkEntry *entry, gpointer data) {
    GSettings *valent = data;
    g_autofree char *current = g_settings_get_string(valent, "name");
    g_autofree char *clean = g_strstrip(g_strdup(gtk_entry_get_text(entry)));
    if (g_strcmp0(clean, current) != 0)
        g_settings_set_string(valent, "name", clean);
}

static gboolean name_left(GtkWidget *entry, GdkEvent *event, gpointer data) {
    (void)event;
    name_commit(GTK_ENTRY(entry), data);
    return FALSE;
}

static GSettings *valent_settings(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "ca.andyholmes.Valent", TRUE)
                                               : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

static void phone_list(GtkWidget *body) {
    GPtrArray *all = fg_phone_devices();
    GtkWidget *mine = NULL, *requests = NULL, *nearby = NULL;
    for (guint i = 0; i < all->len; i++) {
        const FgPhone *p = g_ptr_array_index(all, i);
        gboolean connected = p->state & FG_PHONE_CONNECTED;
        g_autofree char *status = fg_phone_status_text(p);
        if (p->state & FG_PHONE_PAIRED) {
            if (!mine)
                mine = fg_group(body, "My phones");
            GtkWidget *row = fg_icon_row(mine, fg_tile(fg_phone_icon(p), connected ? "active" : NULL), p->name, status,
                                         fg_chevron(), TRUE);
            tag(row, p);
            g_signal_connect(row, "clicked", G_CALLBACK(open_details), NULL);
        } else if (p->state & FG_PHONE_PAIR_INCOMING) {
            if (!requests)
                requests = fg_group(body, "Pairing requests");
            GtkWidget *answers = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *no = button("Decline", p, G_CALLBACK(press), "unpair");
            GtkWidget *yes = button("Accept", p, G_CALLBACK(press), "pair");
            gtk_style_context_add_class(gtk_widget_get_style_context(yes), "suggested-action");
            g_autofree char *no_name = g_strdup_printf("Decline %s", p->name);
            g_autofree char *yes_name = g_strdup_printf("Accept %s", p->name);
            atk_object_set_name(gtk_widget_get_accessible(no), no_name);
            atk_object_set_name(gtk_widget_get_accessible(yes), yes_name);
            gtk_box_pack_start(GTK_BOX(answers), no, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(answers), yes, FALSE, FALSE, 0);
            fg_icon_row(requests, fg_tile(fg_phone_icon(p), "green"), p->name,
                        "Wants to pair. Accept only if the phone shows the same key.", answers, FALSE);
        } else if (connected) {
            if (!nearby)
                nearby = fg_group(body, "Nearby");
            gboolean waiting = p->state & FG_PHONE_PAIR_OUTGOING;
            GtkWidget *row = fg_icon_row(nearby, fg_tile(fg_phone_icon(p), NULL), p->name,
                                         waiting ? "Accept the request on the phone" : "Click to pair", NULL, !waiting);
            if (!waiting) {
                tag(row, p);
                g_signal_connect(row, "clicked", G_CALLBACK(press), "pair");
                g_autofree char *verb = g_strdup_printf("Pair %s", p->name);
                atk_object_set_name(gtk_widget_get_accessible(row), verb);
            }
        }
    }
    if (!nearby) {
        nearby = fg_group(body, "Nearby");
        GtkWidget *spinner = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spinner));
        fg_row(nearby, "Looking for phones…",
               "Install KDE Connect on the phone and join the same Wi-Fi network as this computer.", spinner);
    }
}

void fg_phone_page(GtkWidget *body, GSettings *desktop) {
    static gboolean watching;
    if (!watching)
        fg_phone_watch(phones_changed, NULL);
    watching = TRUE;
    gboolean on = g_settings_get_boolean(desktop, "phone-integration");
    const FgPhone *shown = on ? fg_phone_find(shown_id) : NULL;
    if (shown && (shown->state & FG_PHONE_PAIRED)) {
        details(body, shown);
        return;
    }
    back_to_list();
    GtkWidget *card = fg_group(body, "Phone");
    if (!fg_phone_installed()) {
        fg_icon_row(card, fg_tile("phone-symbolic", "green"), "Valent is not installed",
                    "Phone integration uses Valent, a small GTK app that speaks the KDE Connect protocol without "
                    "the KDE libraries. Install the valent package, then open KDE Connect on the phone.",
                    NULL, FALSE);
        return;
    }
    GtkWidget *sw = gtk_switch_new();
    g_settings_bind(desktop, "phone-integration", sw, "active", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(sw), "Phone integration");
    GSettings *valent = valent_settings();
    g_autofree char *name = valent ? g_settings_get_string(valent, "name") : NULL;
    if (!name || !*name) {
        g_free(name);
        name = g_strdup(g_get_host_name());
    }
    g_autofree char *detail = !on ? g_strdup("Off")
                              : fg_phone_running() ? g_strdup_printf("Phones on this network see this computer as “%s”", name)
                                                   : g_strdup("Starting…");
    fg_icon_row(card, fg_tile("phone-symbolic", on ? "green" : NULL), "Phone integration", detail, sw, FALSE);
    if (!on) {
        g_clear_object(&valent);
        return;
    }
    if (!fg_phone_running()) {
        /* The shell starts Valent with the session; start it here once if it is not up. */
        if (fg_phone_known() && !asked_start) {
            fg_phone_start();
            asked_start = TRUE;
        }
        g_clear_object(&valent);
        return;
    }
    if (valent) {
        GtkWidget *entry = gtk_entry_new();
        g_autofree char *current = g_settings_get_string(valent, "name");
        gtk_entry_set_text(GTK_ENTRY(entry), current);
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), g_get_host_name());
        gtk_entry_set_width_chars(GTK_ENTRY(entry), 22);
        g_signal_connect(entry, "activate", G_CALLBACK(name_commit), valent);
        g_signal_connect(entry, "focus-out-event", G_CALLBACK(name_left), valent);
        g_object_set_data_full(G_OBJECT(entry), "fg-settings", valent, g_object_unref);
        fg_row(card, "Computer name", "The name phones show for this computer", entry);
    }
    phone_list(body);
}
