#include "network.h"
#include <nm-secret-agent-old.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

NMClient *fg_nm;
static gboolean connecting;
static char *failure;

/* A password prompt owned by Settings. Returns NULL when cancelled. */
static char *ask_password(const char *title, const char *detail) {
    GtkWidget *dialog = gtk_dialog_new_with_buttons(title, fg_settings_window,
                                                    GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                    "Cancel", GTK_RESPONSE_CANCEL, "Connect",
                                                    GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    GtkWidget *text = gtk_label_new(detail);
    gtk_label_set_line_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    atk_object_set_name(gtk_widget_get_accessible(entry), "Password");
    GtkWidget *show = gtk_check_button_new_with_label("Show password");
    g_object_bind_property(show, "active", entry, "visibility", G_BINDING_DEFAULT);
    gtk_box_pack_start(GTK_BOX(box), text, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), show, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), box);
    gtk_widget_show_all(dialog);
    char *password = NULL;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT &&
        *gtk_entry_get_text(GTK_ENTRY(entry)))
        password = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
    gtk_widget_destroy(dialog);
    return password;
}

/* While Settings is open it answers NetworkManager's Wi-Fi password requests itself, so a
 * rejected password is asked again here, and cancelling leaves the previous state. */
typedef struct {
    NMSecretAgentOld parent;
} FgAgent;
typedef struct {
    NMSecretAgentOldClass parent;
} FgAgentClass;
G_DEFINE_TYPE(FgAgent, fg_agent, NM_TYPE_SECRET_AGENT_OLD)

static void agent_get_secrets(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                              const char *setting, const char **hints,
                              NMSecretAgentGetSecretsFlags flags,
                              NMSecretAgentOldGetSecretsFunc callback, gpointer data) {
    (void)path;
    (void)hints;
    NMSettingWireless *wireless = nm_connection_get_setting_wireless(connection);
    if (!wireless || g_strcmp0(setting, NM_SETTING_WIRELESS_SECURITY_SETTING_NAME) != 0 ||
        !(flags & NM_SECRET_AGENT_GET_SECRETS_FLAG_ALLOW_INTERACTION)) {
        GError *error = g_error_new_literal(NM_SECRET_AGENT_ERROR, NM_SECRET_AGENT_ERROR_NO_SECRETS,
                                            "Stillo Settings only supplies Wi-Fi passwords");
        callback(agent, connection, NULL, error, data);
        g_error_free(error);
        return;
    }
    GBytes *ssid = nm_setting_wireless_get_ssid(wireless);
    g_autofree char *name =
        ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid))
             : g_strdup(nm_connection_get_id(connection));
    g_autofree char *detail =
        flags & NM_SECRET_AGENT_GET_SECRETS_FLAG_REQUEST_NEW
            ? g_strdup_printf("The password for “%s” was not accepted. Enter it again.", name)
            : g_strdup_printf("Enter the password for “%s”.", name);
    g_autofree char *password = ask_password("Wi-Fi password", detail);
    if (!password) {
        GError *error = g_error_new_literal(NM_SECRET_AGENT_ERROR, NM_SECRET_AGENT_ERROR_USER_CANCELED,
                                            "The password request was cancelled");
        callback(agent, connection, NULL, error, data);
        g_error_free(error);
        return;
    }
    GVariantBuilder security;
    g_variant_builder_init(&security, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&security, "{sv}", NM_SETTING_WIRELESS_SECURITY_PSK,
                          g_variant_new_string(password));
    GVariantBuilder all;
    g_variant_builder_init(&all, NM_VARIANT_TYPE_CONNECTION);
    g_variant_builder_add(&all, "{sa{sv}}", NM_SETTING_WIRELESS_SECURITY_SETTING_NAME, &security);
    GVariant *secrets = g_variant_ref_sink(g_variant_builder_end(&all));
    callback(agent, connection, secrets, NULL, data);
    g_variant_unref(secrets);
}
static void agent_cancel(NMSecretAgentOld *agent, const char *path, const char *setting) {
    (void)agent;
    (void)path;
    (void)setting;
}
static void agent_save(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                       NMSecretAgentOldSaveSecretsFunc callback, gpointer data) {
    (void)path;
    callback(agent, connection, NULL, data); /* NetworkManager stores system-owned secrets. */
}
static void agent_delete(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                         NMSecretAgentOldDeleteSecretsFunc callback, gpointer data) {
    (void)path;
    callback(agent, connection, NULL, data);
}
static void fg_agent_init(FgAgent *agent) { (void)agent; }
static void fg_agent_class_init(FgAgentClass *klass) {
    NMSecretAgentOldClass *agent = NM_SECRET_AGENT_OLD_CLASS(klass);
    agent->get_secrets = agent_get_secrets;
    agent->cancel_get_secrets = agent_cancel;
    agent->save_secrets = agent_save;
    agent->delete_secrets = agent_delete;
}
static NMSecretAgentOld *agent;
static gboolean agent_starting;
static void agent_ready(GObject *source, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *error = NULL;
    GObject *made = g_async_initable_new_finish(G_ASYNC_INITABLE(source), res, &error);
    if (made)
        agent = NM_SECRET_AGENT_OLD(made);
    else
        g_warning("Wi-Fi password prompts stay with the shell: %s", error->message);
    g_clear_error(&error);
    agent_starting = FALSE;
}

static gboolean visible(void) {
    return fg_settings_page == NETWORK || fg_settings_page == WIFI || fg_settings_page == VPN;
}
static void changed(GObject *source, GParamSpec *property, gpointer user) {
    (void)source;
    (void)property;
    (void)user;
    if (visible() && !fg_nm_editing())
        fg_refresh_later();
}
static void ready(GObject *source, GAsyncResult *res, gpointer user) {
    (void)source;
    (void)user;
    GError *error = NULL;
    fg_nm = nm_client_new_finish(res, &error);
    connecting = FALSE;
    g_clear_pointer(&failure, g_free);
    if (error) {
        failure = g_strdup(error->message);
        g_error_free(error);
    }
    if (fg_nm) {
        const char *signals[] = {"notify::nm-running",         "notify::devices",
                                 "notify::active-connections", "notify::connections",
                                 "notify::wireless-enabled",   "notify::state"};
        for (guint i = 0; i < G_N_ELEMENTS(signals); ++i)
            g_signal_connect(fg_nm, signals[i], G_CALLBACK(changed), NULL);
        if (!agent && !agent_starting) { /* registering waits on NetworkManager: never on the page */
            agent_starting = TRUE;
            g_async_initable_new_async(fg_agent_get_type(), G_PRIORITY_DEFAULT, NULL, agent_ready, NULL,
                                       NM_SECRET_AGENT_OLD_IDENTIFIER, "org.stillo.Settings",
                                       NM_SECRET_AGENT_OLD_AUTO_REGISTER, TRUE, NULL);
        }
    }
    if (visible())
        fg_refresh_later();
}

static void result(GError *error) {
    if (error) {
        fg_error(error->message);
        g_error_free(error);
    }
    if (visible())
        fg_refresh_later();
}
static void activated(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *e = NULL;
    NMActiveConnection *active = nm_client_activate_connection_finish(NM_CLIENT(obj), res, &e);
    g_clear_object(&active);
    result(e);
}
/* A network joined from Settings keeps its new profile only if it connects. */
static void joined_state(NMActiveConnection *active, guint state, guint reason, gpointer data) {
    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
        g_signal_handlers_disconnect_by_func(active, joined_state, NULL);
        g_object_unref(active);
        changed(NULL, NULL, NULL);
        return;
    }
    if (state != NM_ACTIVE_CONNECTION_STATE_DEACTIVATED)
        return;
    NMRemoteConnection *profile = nm_active_connection_get_connection(active);
    if (profile)
        nm_remote_connection_delete_async(profile, NULL, NULL, NULL);
    g_signal_handlers_disconnect_by_func(active, joined_state, NULL);
    /* A secured join that ends before connecting failed on its password, or the retry was cancelled. */
    gboolean protected_join = GPOINTER_TO_INT(data);
    const char *why = protected_join || reason == NM_ACTIVE_CONNECTION_STATE_REASON_NO_SECRETS ||
                              reason == NM_ACTIVE_CONNECTION_STATE_REASON_LOGIN_FAILED
                          ? "The network did not accept the password, or the request was cancelled."
                          : "The network could not be joined.";
    g_autofree char *message = g_strdup_printf("Could not connect to “%s”. %s",
                                               nm_active_connection_get_id(active), why);
    g_object_unref(active);
    fg_error(message);
    changed(NULL, NULL, NULL);
}
static void added(GObject *obj, GAsyncResult *res, gpointer data) {
    GError *e = NULL;
    NMActiveConnection *active = nm_client_add_and_activate_connection_finish(NM_CLIENT(obj), res, &e);
    if (active)
        g_signal_connect(active, "state-changed", G_CALLBACK(joined_state), data);
    result(e);
}
static void forgotten(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *e = NULL;
    nm_remote_connection_delete_finish(NM_REMOTE_CONNECTION(obj), res, &e);
    result(e);
}
static void leave_details(void);
static void forget(GtkButton *button, gpointer data) {
    (void)data;
    NMRemoteConnection *profile = g_object_get_data(G_OBJECT(button), "profile");
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_OTHER,
                                            GTK_BUTTONS_NONE, "Forget “%s”?",
                                            nm_connection_get_id(NM_CONNECTION(profile)));
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask),
                                             "Its saved password and settings are removed.");
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Forget",
                           GTK_RESPONSE_ACCEPT, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(gtk_dialog_get_widget_for_response(GTK_DIALOG(ask), GTK_RESPONSE_ACCEPT)), "destructive-action");
    gboolean yes = gtk_dialog_run(GTK_DIALOG(ask)) == GTK_RESPONSE_ACCEPT;
    gtk_widget_destroy(ask);
    if (!yes)
        return;
    gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
    leave_details();
    nm_remote_connection_delete_async(profile, NULL, forgotten, NULL);
}
GtkWidget *fg_nm_forget_button(NMConnection *profile) {
    GtkWidget *b = gtk_button_new_with_label("Forget");
    g_object_set_data_full(G_OBJECT(b), "profile", g_object_ref(profile), g_object_unref);
    g_signal_connect(b, "clicked", G_CALLBACK(forget), NULL);
    return b;
}
gboolean fg_nm_secured(NMAccessPoint *ap) {
    return nm_access_point_get_wpa_flags(ap) != NM_802_11_AP_SEC_NONE ||
           nm_access_point_get_rsn_flags(ap) != NM_802_11_AP_SEC_NONE ||
           (nm_access_point_get_flags(ap) & NM_802_11_AP_FLAGS_PRIVACY);
}
static NMConnection *partial_wifi(NMAccessPoint *ap, const char *name, const char *password) {
    NMConnection *c = nm_simple_connection_new();
    NMSettingConnection *s_con = NM_SETTING_CONNECTION(nm_setting_connection_new());
    g_object_set(s_con, NM_SETTING_CONNECTION_ID, name, NULL);
    nm_connection_add_setting(c, NM_SETTING(s_con));
    if (password) {
        NM80211ApSecurityFlags rsn = nm_access_point_get_rsn_flags(ap);
        gboolean sae = (rsn & NM_802_11_AP_SEC_KEY_MGMT_SAE) && !(rsn & NM_802_11_AP_SEC_KEY_MGMT_PSK);
        NMSettingWirelessSecurity *sec =
            NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
        g_object_set(sec, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, sae ? "sae" : "wpa-psk",
                     NM_SETTING_WIRELESS_SECURITY_PSK, password, NULL);
        nm_connection_add_setting(c, NM_SETTING(sec));
    }
    return c;
}
static void deactivated(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *e = NULL;
    nm_client_deactivate_connection_finish(NM_CLIENT(obj), res, &e);
    result(e);
}
static void scanned(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *e = NULL;
    nm_device_wifi_request_scan_finish(NM_DEVICE_WIFI(obj), res, &e);
    result(e);
}

static void act(GtkButton *button, gpointer unused) {
    (void)unused;
    NMActiveConnection *active = g_object_get_data(G_OBJECT(button), "active");
    NMConnection *profile = g_object_get_data(G_OBJECT(button), "profile");
    NMDevice *device = g_object_get_data(G_OBJECT(button), "device");
    NMAccessPoint *ap = g_object_get_data(G_OBJECT(button), "ap");
    const char *target = ap ? nm_object_get_path(NM_OBJECT(ap)) : NULL;
    if (active) {
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        nm_client_deactivate_connection_async(fg_nm, active, NULL, deactivated, NULL);
    } else if (profile) {
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        nm_client_activate_connection_async(fg_nm, profile, device, target, NULL, activated, NULL);
    } else {
        NMConnection *partial = NULL;
        gboolean protected_join = FALSE;
        if (ap) {
            GBytes *ssid = nm_access_point_get_ssid(ap);
            g_autofree char *name =
                ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid))
                     : g_strdup("Wi-Fi");
            g_autofree char *password = NULL;
            if (fg_nm_secured(ap)) {
                g_autofree char *detail =
                    g_strdup_printf("“%s” is protected. Enter its password to join.", name);
                password = ask_password("Join Wi-Fi network", detail);
                if (!password)
                    return; /* Cancelled: nothing changes. */
            }
            protected_join = password != NULL;
            partial = partial_wifi(ap, name, password);
        }
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        nm_client_add_and_activate_connection_async(fg_nm, partial, device, target, NULL, added,
                                                    GINT_TO_POINTER(protected_join));
        g_clear_object(&partial);
    }
}
static void hold(GtkWidget *button, const char *key, gpointer object) {
    if (object)
        g_object_set_data_full(G_OBJECT(button), key, g_object_ref(object), g_object_unref);
}
GtkWidget *fg_nm_action(NMActiveConnection *active, NMConnection *profile, NMDevice *d, NMAccessPoint *ap) {
    GtkWidget *b = gtk_button_new_with_label(active ? "Disconnect" : "Connect");
    hold(b, "active", active);
    hold(b, "profile", profile);
    hold(b, "device", d);
    hold(b, "ap", ap);
    g_signal_connect(b, "clicked", G_CALLBACK(act), NULL);
    return b;
}

static NMConnection *compatible(NMDevice *d, NMAccessPoint *ap) {
    const GPtrArray *all = nm_client_get_connections(fg_nm);
    for (guint i = 0; all && i < all->len; ++i) {
        NMConnection *p = g_ptr_array_index(all, i);
        if (nm_device_connection_valid(d, p) && (!ap || nm_access_point_connection_valid(ap, p)))
            return p;
    }
    return NULL;
}
const char *fg_nm_address(NMDevice *d) {
    NMIPConfig *config = nm_device_get_ip4_config(d);
    if (!config)
        config = nm_device_get_ip6_config(d);
    GPtrArray *a = config ? nm_ip_config_get_addresses(config) : NULL;
    return a && a->len ? nm_ip_address_get_address(g_ptr_array_index(a, 0)) : NULL;
}
/* ---- Subpages: one connection's details, as macOS opens a network's Details sheet. ---- */

static char *detail_key[PAGE_COUNT]; /* the connection shown on each page: a profile UUID or "device:IFACE" */
static gint64 last_scan;

static void close_details(void) {
    g_clear_pointer(&detail_key[fg_settings_page], g_free);
    fg_nm_details_reset();
}
static void leave_details(void) { /* back to the list once the connection is gone */
    close_details();
    fg_refresh_later();
}
static void open_details(GtkButton *button, gpointer data) {
    (void)data;
    Page page = fg_settings_page;
    g_free(detail_key[page]);
    detail_key[page] = g_strdup(g_object_get_data(G_OBJECT(button), "key"));
    fg_rebuild();
}
static GtkWidget *details_button(const char *key) {
    GtkWidget *b = gtk_button_new_with_label("Details…");
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "fg-subtle");
    g_object_set_data_full(G_OBJECT(b), "key", g_strdup(key), g_free);
    g_signal_connect(b, "clicked", G_CALLBACK(open_details), NULL);
    return b;
}
static void keyed(GtkWidget *row, const char *key) {
    g_object_set_data_full(G_OBJECT(row), "key", g_strdup(key), g_free);
    g_signal_connect(row, "clicked", G_CALLBACK(open_details), NULL);
}

NMActiveConnection *fg_nm_active_for(NMConnection *p) {
    const GPtrArray *active = nm_client_get_active_connections(fg_nm);
    for (guint j = 0; p && active && j < active->len; ++j) {
        NMActiveConnection *candidate = g_ptr_array_index(active, j);
        if (g_strcmp0(nm_connection_get_uuid(p), nm_active_connection_get_uuid(candidate)) == 0)
            return candidate;
    }
    return NULL;
}

static const char *signal_icon(guint strength) {
    return strength > 75 ? "network-wireless-signal-excellent-symbolic"
           : strength > 50 ? "network-wireless-signal-good-symbolic"
           : strength > 25 ? "network-wireless-signal-ok-symbolic"
                           : "network-wireless-signal-weak-symbolic";
}

char *fg_nm_ssid(NMAccessPoint *ap) {
    GBytes *ssid = ap ? nm_access_point_get_ssid(ap) : NULL;
    return ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid)) : NULL;
}

/* A row that joins or connects when clicked: the same work the Connect button did. */
static void row_act(GtkWidget *row, NMActiveConnection *active, NMConnection *profile, NMDevice *d, NMAccessPoint *ap) {
    hold(row, "active", active);
    hold(row, "profile", profile);
    hold(row, "device", d);
    hold(row, "ap", ap);
    g_signal_connect(row, "clicked", G_CALLBACK(act), NULL);
}

static void ethernet(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Ethernet");
    const GPtrArray *all = nm_client_get_devices(fg_nm);
    guint count = 0;
    for (guint i = 0; all && i < all->len; ++i) {
        NMDevice *d = g_ptr_array_index(all, i);
        if (nm_device_get_device_type(d) != NM_DEVICE_TYPE_ETHERNET)
            continue;
        count++;
        NMActiveConnection *a = nm_device_get_active_connection(d);
        const char *address = fg_nm_address(d);
        gboolean unplugged = nm_device_get_state(d) == NM_DEVICE_STATE_UNAVAILABLE;
        g_autofree char *detail = a ? g_strdup_printf("Connected%s%s · %s", address ? " · " : "", address ? address : "",
                                                      nm_device_get_iface(d))
                                    : g_strdup_printf("%s · %s", unplugged ? "Cable unplugged" : "Not connected",
                                                      nm_device_get_iface(d));
        g_autofree char *key = g_strdup_printf("device:%s", nm_device_get_iface(d));
        GtkWidget *row = fg_icon_row(card, fg_tile("network-wired-symbolic", a ? "active" : NULL),
                                     a ? nm_active_connection_get_id(a) : "Ethernet", detail, fg_chevron(), TRUE);
        keyed(row, key);
    }
    if (!count)
        fg_row(card, "No Ethernet adapters detected", NULL, NULL);
    /* Bridges, bonds, VLANs and other saved connections that are not plain Ethernet. */
    GtkWidget *others = NULL;
    const GPtrArray *profiles = nm_client_get_connections(fg_nm);
    for (guint i = 0; profiles && i < profiles->len; ++i) {
        NMConnection *p = g_ptr_array_index(profiles, i);
        const char *type = nm_connection_get_connection_type(p);
        if (!type || g_str_equal(type, NM_SETTING_WIRED_SETTING_NAME) || g_str_equal(type, NM_SETTING_WIRELESS_SETTING_NAME) ||
            g_str_equal(type, NM_SETTING_VPN_SETTING_NAME) || g_str_equal(type, NM_SETTING_WIREGUARD_SETTING_NAME) ||
            g_str_equal(type, NM_SETTING_LOOPBACK_SETTING_NAME))
            continue;
        /* Connections other software made, such as container bridges, are not the user's to edit. */
        if (NM_IS_REMOTE_CONNECTION(p) &&
            (nm_remote_connection_get_flags(NM_REMOTE_CONNECTION(p)) &
             (NM_SETTINGS_CONNECTION_FLAG_EXTERNAL | NM_SETTINGS_CONNECTION_FLAG_VOLATILE)))
            continue;
        if (!others)
            others = fg_group(body, "Other connections");
        NMActiveConnection *a = fg_nm_active_for(p);
        GtkWidget *row = fg_icon_row(others, fg_tile("network-wired-symbolic", a ? "active" : NULL), nm_connection_get_id(p),
                                     a ? "Connected" : "Not connected", fg_chevron(), TRUE);
        keyed(row, nm_connection_get_uuid(p));
    }
}

static gboolean radio(GtkSwitch *s, gboolean state, gpointer data) {
    (void)s;
    (void)data;
    fg_set_property(nm_client_get_dbus_connection(fg_nm), NM_DBUS_SERVICE, NM_DBUS_PATH, NM_DBUS_INTERFACE,
                    "WirelessEnabled", g_variant_new_boolean(state));
    return TRUE;
}

static NMConnection *saved_for(NMDevice *d, NMAccessPoint *ap) {
    return compatible(d, ap);
}

static void wifi(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Wi-Fi");
    const GPtrArray *all = nm_client_get_devices(fg_nm);
    NMDeviceWifi *w = NULL;
    for (guint i = 0; all && i < all->len && !w; ++i) {
        NMDevice *d = g_ptr_array_index(all, i);
        if (NM_IS_DEVICE_WIFI(d) && nm_device_get_managed(d)) /* unmanaged radios belong to other software */
            w = NM_DEVICE_WIFI(d);
    }
    if (!w) {
        fg_icon_row(card, fg_tile("network-wireless-symbolic", NULL), "No Wi-Fi adapter detected",
                    "A wireless adapter is required to scan and join networks.", NULL, FALSE);
        return;
    }
    NMDevice *d = NM_DEVICE(w);
    gboolean on = nm_client_wireless_get_enabled(fg_nm), hardware = nm_client_wireless_hardware_get_enabled(fg_nm);
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), on);
    gtk_widget_set_sensitive(sw, hardware);
    g_signal_connect(sw, "state-set", G_CALLBACK(radio), NULL);
    atk_object_set_name(gtk_widget_get_accessible(sw), "Wi-Fi");
    fg_icon_row(card, fg_tile("network-wireless-symbolic", "blue"), "Wi-Fi",
                hardware ? nm_device_get_iface(d) : "Turned off by a hardware switch.", sw, FALSE);
    if (!on)
        return;
    /* Networks in range, one row each, strongest access point first. */
    if (g_get_monotonic_time() - last_scan > 30 * G_USEC_PER_SEC) {
        last_scan = g_get_monotonic_time();
        nm_device_wifi_request_scan_async(w, NULL, scanned, NULL);
    }
    const GPtrArray *aps = nm_device_wifi_get_access_points(w);
    NMAccessPoint *current = nm_device_wifi_get_active_access_point(w);
    NMActiveConnection *active = nm_device_get_active_connection(d);
    GHashTable *best = g_hash_table_new_full(g_bytes_hash, g_bytes_equal, (GDestroyNotify)g_bytes_unref, NULL);
    for (guint n = 0; aps && n < aps->len; ++n) {
        NMAccessPoint *ap = g_ptr_array_index(aps, n);
        GBytes *ssid = nm_access_point_get_ssid(ap);
        if (!ssid)
            continue;
        NMAccessPoint *seen = g_hash_table_lookup(best, ssid);
        if (ap == current || !seen || (seen != current && nm_access_point_get_strength(ap) > nm_access_point_get_strength(seen)))
            g_hash_table_replace(best, g_bytes_ref(ssid), ap);
    }
    GList *in_range = g_hash_table_get_values(best);
    GPtrArray *sorted = g_ptr_array_new();
    for (GList *p = in_range; p; p = p->next)
        g_ptr_array_add(sorted, p->data);
    g_list_free(in_range);
    /* strongest first */
    for (guint i = 0; i < sorted->len; i++)
        for (guint j = i + 1; j < sorted->len; j++)
            if (nm_access_point_get_strength(sorted->pdata[j]) > nm_access_point_get_strength(sorted->pdata[i])) {
                gpointer t = sorted->pdata[i];
                sorted->pdata[i] = sorted->pdata[j];
                sorted->pdata[j] = t;
            }
    if (current && active) {
        g_autofree char *name = fg_nm_ssid(current);
        NMConnection *p = NM_CONNECTION(nm_active_connection_get_connection(active));
        GtkWidget *end = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_box_pack_start(GTK_BOX(end), fg_check(TRUE), FALSE, FALSE, 0);
        if (p)
            gtk_box_pack_start(GTK_BOX(end), details_button(nm_connection_get_uuid(p)), FALSE, FALSE, 0);
        g_autofree char *detail = g_strdup_printf("Connected · %u%% signal", nm_access_point_get_strength(current));
        fg_icon_row(card, fg_tile(signal_icon(nm_access_point_get_strength(current)), "active"),
                    name ? name : "Hidden network", detail, end, FALSE);
    }
    GtkWidget *known = NULL, *others = NULL;
    GHashTable *listed = g_hash_table_new(g_str_hash, g_str_equal); /* saved profiles shown in range */
    for (guint i = 0; i < sorted->len; i++) {
        NMAccessPoint *ap = sorted->pdata[i];
        if (ap == current && active)
            continue;
        g_autofree char *name = fg_nm_ssid(ap);
        if (!name || !*name)
            continue;
        NMConnection *p = saved_for(d, ap);
        guint strength = nm_access_point_get_strength(ap);
        GtkWidget *lock = fg_nm_secured(ap) ? gtk_image_new_from_icon_name("network-wireless-encrypted-symbolic", GTK_ICON_SIZE_MENU)
                                      : NULL;
        if (lock)
            gtk_style_context_add_class(gtk_widget_get_style_context(lock), "fg-chevron");
        g_autofree char *detail = g_strdup_printf("%u%% signal%s", strength, lock ? " · secured" : "");
        if (p) {
            g_hash_table_add(listed, (gpointer)nm_connection_get_uuid(p));
            if (!known)
                known = fg_group(body, "Known networks");
            GtkWidget *end = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
            if (lock)
                gtk_box_pack_start(GTK_BOX(end), lock, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(end), details_button(nm_connection_get_uuid(p)), FALSE, FALSE, 0);
            GtkWidget *row = fg_icon_row(known, fg_tile(signal_icon(strength), NULL), name, detail, end, TRUE);
            row_act(row, NULL, p, d, ap);
        } else {
            if (!others)
                others = fg_group(body, "Other networks");
            GtkWidget *row = fg_icon_row(others, fg_tile(signal_icon(strength), NULL), name, detail, lock, TRUE);
            row_act(row, NULL, NULL, d, ap);
        }
    }
    /* Saved networks out of range, so they can still be edited or forgotten. */
    const GPtrArray *profiles = nm_client_get_connections(fg_nm);
    NMConnection *now = active ? NM_CONNECTION(nm_active_connection_get_connection(active)) : NULL;
    for (guint i = 0; profiles && i < profiles->len; ++i) {
        NMConnection *p = g_ptr_array_index(profiles, i);
        if (!nm_connection_is_type(p, NM_SETTING_WIRELESS_SETTING_NAME) || p == now ||
            g_hash_table_contains(listed, nm_connection_get_uuid(p)))
            continue;
        if (!known)
            known = fg_group(body, "Known networks");
        GtkWidget *row = fg_icon_row(known, fg_tile("network-wireless-offline-symbolic", NULL), nm_connection_get_id(p),
                                     "Not in range", fg_chevron(), TRUE);
        keyed(row, nm_connection_get_uuid(p));
    }
    if (!sorted->len && !(current && active))
        fg_row(fg_group(body, "Other networks"), "Looking for networks…", NULL, NULL);
    g_hash_table_unref(listed);
    g_ptr_array_free(sorted, TRUE);
    g_hash_table_unref(best);
}

static void imported(GObject *source, GAsyncResult *res, gpointer data) {
    g_autofree char *file = data;
    g_autofree char *err = NULL;
    GError *e = NULL;
    GSubprocess *p = G_SUBPROCESS(source);
    if (!g_subprocess_communicate_utf8_finish(p, res, NULL, &err, &e) && e) {
        fg_error(e->message);
        g_error_free(e);
    } else if (!g_subprocess_get_successful(p)) {
        g_autofree char *base = g_path_get_basename(file);
        g_autofree char *message = g_strdup_printf("Could not import %s: %s", base,
                                                   err && *err ? g_strstrip(err) : "unknown error");
        fg_error(message);
    }
    changed(NULL, NULL, NULL);
}
/* NetworkManager's own importers parse the files; Settings only picks the type. */
static void fg_import_vpn_file(const char *file) {
    const char *type = g_str_has_suffix(file, ".ovpn") ? "openvpn" : "wireguard";
    GError *e = NULL;
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                      &e, "nmcli", "connection", "import", "type", type, "file", file,
                                      NULL);
    if (!p) {
        fg_error(e->message);
        g_error_free(e);
        return;
    }
    g_subprocess_communicate_utf8_async(p, NULL, NULL, imported, g_strdup(file));
    g_object_unref(p);
}
static void import_vpn(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    GtkFileChooserNative *chooser = gtk_file_chooser_native_new(
        "Import VPN", fg_settings_window, GTK_FILE_CHOOSER_ACTION_OPEN, "Import", "Cancel");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "WireGuard and OpenVPN files");
    gtk_file_filter_add_pattern(filter, "*.conf");
    gtk_file_filter_add_pattern(filter, "*.ovpn");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser), filter);
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *file = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        if (file)
            fg_import_vpn_file(file);
    }
    g_object_unref(chooser);
}
static gboolean vpn_switch(GtkSwitch *sw, gboolean state, gpointer data) {
    (void)data;
    NMConnection *p = g_object_get_data(G_OBJECT(sw), "profile");
    NMActiveConnection *a = fg_nm_active_for(p);
    if (state && !a)
        nm_client_activate_connection_async(fg_nm, p, NULL, NULL, NULL, activated, NULL);
    else if (!state && a)
        nm_client_deactivate_connection_async(fg_nm, a, NULL, deactivated, NULL);
    return FALSE; /* the switch moves now; the page follows NetworkManager's answer */
}

static void vpns(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "VPN");
    guint count = 0;
    const GPtrArray *profiles = nm_client_get_connections(fg_nm);
    for (guint i = 0; profiles && i < profiles->len; ++i) {
        NMConnection *p = g_ptr_array_index(profiles, i);
        if (!nm_connection_is_type(p, NM_SETTING_VPN_SETTING_NAME) &&
            !nm_connection_is_type(p, NM_SETTING_WIREGUARD_SETTING_NAME))
            continue;
        ++count;
        NMActiveConnection *a = fg_nm_active_for(p);
        GtkWidget *end = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *sw = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(sw), a != NULL);
        g_object_set_data_full(G_OBJECT(sw), "profile", g_object_ref(p), g_object_unref);
        g_autofree char *spoken = g_strdup_printf("Connect %s", nm_connection_get_id(p));
        atk_object_set_name(gtk_widget_get_accessible(sw), spoken);
        g_signal_connect(sw, "state-set", G_CALLBACK(vpn_switch), NULL);
        gtk_box_pack_start(GTK_BOX(end), sw, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(end), fg_chevron(), FALSE, FALSE, 0);
        const char *kind = nm_connection_is_type(p, NM_SETTING_WIREGUARD_SETTING_NAME) ? "WireGuard" : "VPN";
        g_autofree char *detail = g_strdup_printf("%s · %s", a ? "Connected" : "Not connected", kind);
        GtkWidget *row = fg_icon_row(card, fg_tile("network-vpn-symbolic", a ? "active" : NULL), nm_connection_get_id(p),
                                     detail, end, TRUE);
        keyed(row, nm_connection_get_uuid(p));
    }
    if (!count)
        fg_icon_row(card, fg_tile("network-vpn-symbolic", NULL), "No VPN configurations",
                    "Import a WireGuard or OpenVPN file below.", NULL, FALSE);
    GtkWidget *import = gtk_button_new_with_label("Import…");
    g_signal_connect(import, "clicked", G_CALLBACK(import_vpn), NULL);
    fg_row(fg_group(body, "Add a VPN"), "Import from file",
           "WireGuard .conf or OpenVPN .ovpn. Other types use the connection editor.", import);
}

static NMDevice *device_named(const char *iface) {
    const GPtrArray *all = nm_client_get_devices(fg_nm);
    for (guint i = 0; all && i < all->len; ++i)
        if (g_strcmp0(nm_device_get_iface(g_ptr_array_index(all, i)), iface) == 0)
            return g_ptr_array_index(all, i);
    return NULL;
}

static void details(GtkWidget *body, Page page) {
    const char *key = detail_key[page];
    if (g_str_equal(key, "proxy")) {
        fg_nm_proxy_page(body, close_details);
        return;
    }
    NMDevice *d = g_str_has_prefix(key, "device:") ? device_named(key + 7) : NULL;
    NMConnection *p = NULL;
    NMActiveConnection *a = NULL;
    if (d) {
        a = nm_device_get_active_connection(d);
        p = a ? NM_CONNECTION(nm_active_connection_get_connection(a)) : compatible(d, NULL);
    } else {
        p = NM_CONNECTION(nm_client_get_connection_by_uuid(fg_nm, key));
        a = fg_nm_active_for(p);
    }
    if (!p && !d) { /* forgotten or removed meanwhile */
        close_details();
        fg_refresh_later();
        return;
    }
    fg_nm_details(body, page, p, a, d, close_details);
}

static void open_proxy(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    g_free(detail_key[NETWORK]);
    detail_key[NETWORK] = g_strdup("proxy");
    fg_rebuild();
}

void fg_network_page(GtkWidget *body, Page page) {
    if (!fg_nm && !connecting && !failure) {
        connecting = TRUE;
        nm_client_new_async(NULL, ready, NULL);
    }
    if (!fg_nm || !nm_client_get_nm_running(fg_nm)) {
        const char *text = connecting ? "Reading network devices…"
                           : failure  ? failure
                                      : "NetworkManager is unavailable.";
        fg_row(fg_group(body, "Network service"), text, NULL, NULL);
        return;
    }
    const GPtrArray *devices = nm_client_get_devices(fg_nm);
    for (guint i = 0; devices && i < devices->len; ++i) {
        NMDevice *d = g_ptr_array_index(devices, i);
        if (!g_object_get_data(G_OBJECT(d), "fg-observed")) {
            g_object_set_data(G_OBJECT(d), "fg-observed", GINT_TO_POINTER(1));
            g_signal_connect(d, "notify::state", G_CALLBACK(changed), NULL);
            if (NM_IS_DEVICE_WIFI(d))
                g_signal_connect(d, "notify::access-points", G_CALLBACK(changed), NULL);
        }
    }
    if (detail_key[page]) {
        details(body, page);
        return;
    }
    if (page == WIFI)
        wifi(body);
    else if (page == VPN)
        vpns(body);
    else {
        ethernet(body);
        fg_nm_proxy_row(body, open_proxy);
    }
}
