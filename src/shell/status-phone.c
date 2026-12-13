/* The Phone pill in the status panel: the paired phone's name and battery, and a menu to send it files or
 * the clipboard and to ring it. Valent (phone.c) does the talking; pairing and per-phone choices live in
 * Settings > Phone. The shell also starts Valent with the session while Phone integration is on. */
#include "status.h"
#include "phone.h"

static Pill pill = {.id = "phone"};
static GSettings *prefs;
static char *chooser_phone;

static void phone_changed(gpointer data) {
    (void)data;
    status_changed();
}

static void phone_sync(Pill *p) {
    const FgPhone *phone = fg_phone_primary();
    gboolean on = !prefs || g_settings_get_boolean(prefs, "phone-integration");
    g_autofree char *battery = fg_phone_battery_text(phone);
    const char *subtitle = !on ? "Off"
        : !fg_phone_known() ? "Starting…"
        : !fg_phone_running() ? "Not running"
        : !phone ? "No phone paired"
        : !(phone->state & FG_PHONE_CONNECTED) ? "Not connected"
        : battery ? battery : "Connected";
    status_pill_set(p, phone ? fg_phone_icon(phone) : "phone-symbolic", phone ? phone->name : "Phone", subtitle,
                    phone && (phone->state & FG_PHONE_CONNECTED), fg_phone_installed());
}

static void chooser_response(GtkNativeDialog *dialog, int response, gpointer data) {
    (void)data;
    const FgPhone *phone = fg_phone_find(chooser_phone);
    if (response == GTK_RESPONSE_ACCEPT && phone) {
        GSList *uris = gtk_file_chooser_get_uris(GTK_FILE_CHOOSER(dialog));
        GPtrArray *list = g_ptr_array_new();
        for (GSList *u = uris; u; u = u->next) g_ptr_array_add(list, u->data);
        g_ptr_array_add(list, NULL);
        fg_phone_send_uris(phone, (const char *const *)list->pdata);
        g_ptr_array_free(list, TRUE);
        g_slist_free_full(uris, g_free);
    }
    g_object_unref(dialog);
}

static void send_files(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    const FgPhone *phone = fg_phone_primary();
    if (!phone) return;
    status_close();
    g_free(chooser_phone);
    chooser_phone = g_strdup(phone->id);
    g_autofree char *title = g_strdup_printf("Send Files to %s", phone->name);
    GtkFileChooserNative *dialog = gtk_file_chooser_native_new(title, NULL, GTK_FILE_CHOOSER_ACTION_OPEN, "_Send",
                                                               "_Cancel");
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(chooser_response), NULL);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dialog));
}

static void press(GtkButton *button, gpointer data) {
    (void)button;
    const FgPhone *phone = fg_phone_primary();
    if (phone) fg_phone_activate(phone, data, NULL);
    status_close();
}

static void start_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    if (prefs && !g_settings_get_boolean(prefs, "phone-integration"))
        g_settings_set_boolean(prefs, "phone-integration", TRUE); /* settings_changed starts it */
    else
        fg_phone_start();
}

static void menu(GtkWidget *box, gpointer data) {
    (void)data;
    const FgPhone *phone = fg_phone_primary();
    gboolean on = !prefs || g_settings_get_boolean(prefs, "phone-integration");
    if (!on || !fg_phone_running()) {
        status_menu_heading(box, on ? "Phone service is not running" : "Phone integration is off");
        g_signal_connect(status_menu_row(box, "media-playback-start-symbolic", on ? "Start" : "Turn On", NULL, FALSE),
                         "clicked", G_CALLBACK(start_clicked), NULL);
    } else if (!phone) {
        status_menu_heading(box, "No phone paired");
        status_menu_info(box, "Pair", "Open KDE Connect on your phone");
    } else {
        g_autofree char *status = fg_phone_status_text(phone);
        status_menu_info(box, "Status", (phone->state & FG_PHONE_CONNECTED) ? "Connected" : status);
        g_autofree char *battery = fg_phone_battery_text(phone);
        if (battery) status_menu_info(box, "Battery", battery);
        if (phone->state & FG_PHONE_CONNECTED) {
            status_menu_separator(box);
            if (fg_phone_can(phone, "share.uris"))
                g_signal_connect(status_menu_row(box, "document-send-symbolic", "Send Files…", NULL, FALSE), "clicked",
                                 G_CALLBACK(send_files), NULL);
            if (fg_phone_can(phone, "clipboard.push"))
                g_signal_connect(status_menu_row(box, "edit-paste-symbolic", "Send Clipboard", NULL, FALSE), "clicked",
                                 G_CALLBACK(press), (gpointer) "clipboard.push");
            if (fg_phone_can(phone, "findmyphone.ring"))
                g_signal_connect(status_menu_row(box, "audio-volume-high-symbolic", "Ring Phone", NULL, FALSE),
                                 "clicked", G_CALLBACK(press), (gpointer) "findmyphone.ring");
        }
    }
    status_menu_settings(box, "Phone Settings", "phone");
}

static gboolean has_owner(void) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return FALSE;
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", FG_PHONE_SERVICE), G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    gboolean owned = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &owned);
        g_variant_unref(reply);
    }
    g_object_unref(bus);
    return owned;
}

static void integration_changed(GSettings *settings, const char *key, gpointer data) {
    (void)key; (void)data;
    if (g_settings_get_boolean(settings, "phone-integration")) {
        if (!has_owner()) fg_phone_start();
    } else {
        fg_phone_quit();
    }
    status_changed();
}

void status_phone_init(void) {
    pill.sync = phone_sync;
    pill.menu = menu;
    status_pill_register(&pill);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "phone-integration")) {
        prefs = g_settings_new("org.stillo.desktop");
        g_signal_connect(prefs, "changed::phone-integration", G_CALLBACK(integration_changed), NULL);
    }
    if (schema) g_settings_schema_unref(schema);
    fg_phone_watch(phone_changed, NULL);
    fg_phone_clipboard_init();
    /* With the session: a no-op when Valent is missing, off, or already running. */
    if (prefs && g_settings_get_boolean(prefs, "phone-integration") && fg_phone_installed() && !has_owner())
        fg_phone_start();
}
