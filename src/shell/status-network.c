/* Networking in the status panel, through libnm as in Settings: Wi-Fi with its network list and an inline
 * password field, the wired connection with its addresses, and VPN profiles. The shell also answers
 * NetworkManager's Wi-Fi password requests for the session, the job nm-applet used to do. */
#include "status.h"
#include <NetworkManager.h>
#include <nm-secret-agent-old.h>
#include <string.h>

static NMClient *client;
static guint changed_source;
static char *password_for;     /* the SSID whose password field is open */
static char *connecting_to;    /* SSID being joined from the panel */
static char *join_error, *join_error_for;
static gint64 last_scan;
static Pill wifi_pill = {.id = "wifi"}, wired_pill = {.id = "wired"}, vpn_pill = {.id = "vpn"};

static void soon(void);

/* ---- Lookups ---- */

static NMDevice *first_device(NMDeviceType type) {
    const GPtrArray *all = client ? nm_client_get_devices(client) : NULL;
    for (guint i = 0; all && i < all->len; i++) {
        NMDevice *d = g_ptr_array_index(all, i);
        if (nm_device_get_device_type(d) == type && nm_device_get_managed(d)) return d;
    }
    return NULL;
}

static char *ssid_of(NMAccessPoint *ap) {
    GBytes *ssid = ap ? nm_access_point_get_ssid(ap) : NULL;
    return ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid)) : NULL;
}

static gboolean secured(NMAccessPoint *ap) {
    return nm_access_point_get_wpa_flags(ap) != NM_802_11_AP_SEC_NONE ||
           nm_access_point_get_rsn_flags(ap) != NM_802_11_AP_SEC_NONE ||
           (nm_access_point_get_flags(ap) & NM_802_11_AP_FLAGS_PRIVACY);
}

static const char *signal_icon(int strength) {
    if (strength > 80) return "network-wireless-signal-excellent-symbolic";
    if (strength > 55) return "network-wireless-signal-good-symbolic";
    if (strength > 30) return "network-wireless-signal-ok-symbolic";
    if (strength > 5) return "network-wireless-signal-weak-symbolic";
    return "network-wireless-signal-none-symbolic";
}

static NMConnection *saved_for(NMDevice *d, NMAccessPoint *ap) {
    const GPtrArray *all = nm_client_get_connections(client);
    for (guint i = 0; all && i < all->len; i++) {
        NMConnection *p = g_ptr_array_index(all, i);
        if (nm_device_connection_valid(d, p) && nm_access_point_connection_valid(ap, p)) return p;
    }
    return NULL;
}

static const char *address(NMDevice *d, gboolean six) {
    NMIPConfig *config = six ? nm_device_get_ip6_config(d) : nm_device_get_ip4_config(d);
    GPtrArray *list = config ? nm_ip_config_get_addresses(config) : NULL;
    return list && list->len ? nm_ip_address_get_address(g_ptr_array_index(list, 0)) : NULL;
}

static gboolean is_vpn(NMConnection *c) {
    const char *type = nm_connection_get_connection_type(c);
    return g_strcmp0(type, NM_SETTING_VPN_SETTING_NAME) == 0 || g_strcmp0(type, NM_SETTING_WIREGUARD_SETTING_NAME) == 0;
}

static GPtrArray *active_vpns(void) {
    GPtrArray *list = g_ptr_array_new();
    const GPtrArray *all = client ? nm_client_get_active_connections(client) : NULL;
    for (guint i = 0; all && i < all->len; i++) {
        NMActiveConnection *a = g_ptr_array_index(all, i);
        NMRemoteConnection *c = nm_active_connection_get_connection(a);
        if (c && is_vpn(NM_CONNECTION(c))) g_ptr_array_add(list, a);
    }
    return list;
}

/* ---- Bar icon ---- */

const char *status_network_icon(void) {
    if (!client || !nm_client_get_nm_running(client)) return NULL;
    NMActiveConnection *primary = nm_client_get_primary_connection(client);
    if (primary) {
        const GPtrArray *devices = nm_active_connection_get_devices(primary);
        NMDevice *d = devices && devices->len ? g_ptr_array_index(devices, 0) : NULL;
        if (d && NM_IS_DEVICE_WIFI(d)) {
            NMAccessPoint *ap = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(d));
            return signal_icon(ap ? nm_access_point_get_strength(ap) : 0);
        }
        if (d && NM_IS_DEVICE_ETHERNET(d)) return "network-wired-symbolic";
        if (is_vpn(NM_CONNECTION(nm_active_connection_get_connection(primary)))) return "network-vpn-symbolic";
        return "network-wired-symbolic";
    }
    if (first_device(NM_DEVICE_TYPE_WIFI) && nm_client_wireless_get_enabled(client))
        return "network-wireless-offline-symbolic";
    return "network-offline-symbolic";
}

gboolean status_network_vpn(void) {
    g_autoptr(GPtrArray) list = active_vpns();
    return list->len > 0;
}

/* ---- Wi-Fi ---- */

static void wifi_sync(Pill *pill) {
    NMDevice *d = first_device(NM_DEVICE_TYPE_WIFI);
    gboolean on = d && nm_client_wireless_get_enabled(client);
    NMAccessPoint *ap = d ? nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(d)) : NULL;
    g_autofree char *ssid = ssid_of(ap);
    const char *state = !on ? "Off" : ssid ? ssid : connecting_to ? "Connecting…" : "Not connected";
    status_pill_set(pill, !on ? "network-wireless-disabled-symbolic"
                          : ap ? signal_icon(nm_access_point_get_strength(ap)) : "network-wireless-offline-symbolic",
                    "Wi-Fi", state, on, d != NULL);
}

static void wifi_toggle(Pill *pill) {
    (void)pill;
    gboolean on = !nm_client_wireless_get_enabled(client);
    nm_client_dbus_set_property(client, NM_DBUS_PATH, NM_DBUS_INTERFACE, "WirelessEnabled",
                                g_variant_new_boolean(on), 5000, NULL, NULL, NULL);
    status_changed();
}

static void joined(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    NMActiveConnection *active = nm_client_add_and_activate_connection_finish(NM_CLIENT(source), result, &error);
    g_clear_object(&active);
    if (error) {
        g_free(join_error); g_free(join_error_for);
        g_dbus_error_strip_remote_error(error);
        join_error = g_strdup(error->message);
        join_error_for = g_strdup(connecting_to);
        g_error_free(error);
    }
    g_clear_pointer(&connecting_to, g_free);
    soon();
}

static void activated(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    NMActiveConnection *active = nm_client_activate_connection_finish(NM_CLIENT(source), result, &error);
    g_clear_object(&active);
    if (error) {
        g_free(join_error); g_free(join_error_for);
        g_dbus_error_strip_remote_error(error);
        join_error = g_strdup(error->message);
        join_error_for = g_strdup(connecting_to);
        g_error_free(error);
    }
    g_clear_pointer(&connecting_to, g_free);
    soon();
}

static NMAccessPoint *strongest(NMDevice *d, const char *ssid) {
    const GPtrArray *aps = nm_device_wifi_get_access_points(NM_DEVICE_WIFI(d));
    NMAccessPoint *best = NULL;
    for (guint i = 0; aps && i < aps->len; i++) {
        NMAccessPoint *ap = g_ptr_array_index(aps, i);
        g_autofree char *name = ssid_of(ap);
        if (g_strcmp0(name, ssid) == 0 && (!best || nm_access_point_get_strength(ap) > nm_access_point_get_strength(best)))
            best = ap;
    }
    return best;
}

static void join(const char *ssid, const char *password) {
    NMDevice *d = first_device(NM_DEVICE_TYPE_WIFI);
    NMAccessPoint *ap = d ? strongest(d, ssid) : NULL;
    if (!ap) return;
    g_clear_pointer(&join_error, g_free);
    g_clear_pointer(&join_error_for, g_free);
    g_free(connecting_to);
    connecting_to = g_strdup(ssid);
    const char *path = nm_object_get_path(NM_OBJECT(ap));
    NMConnection *saved = saved_for(d, ap);
    if (saved && !password) {
        nm_client_activate_connection_async(client, saved, d, path, NULL, activated, NULL);
    } else {
        NMConnection *partial = nm_simple_connection_new();
        NMSettingConnection *s_con = NM_SETTING_CONNECTION(nm_setting_connection_new());
        g_object_set(s_con, NM_SETTING_CONNECTION_ID, ssid, NULL);
        nm_connection_add_setting(partial, NM_SETTING(s_con));
        if (password) {
            NM80211ApSecurityFlags rsn = nm_access_point_get_rsn_flags(ap);
            gboolean sae = (rsn & NM_802_11_AP_SEC_KEY_MGMT_SAE) && !(rsn & NM_802_11_AP_SEC_KEY_MGMT_PSK);
            NMSettingWirelessSecurity *sec = NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
            g_object_set(sec, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, sae ? "sae" : "wpa-psk",
                         NM_SETTING_WIRELESS_SECURITY_PSK, password, NULL);
            nm_connection_add_setting(partial, NM_SETTING(sec));
        }
        nm_client_add_and_activate_connection_async(client, partial, d, path, NULL, joined, NULL);
        g_object_unref(partial);
    }
    g_clear_pointer(&password_for, g_free);
    status_changed();
}

static void network_clicked(GtkButton *button, gpointer data) {
    (void)data;
    const char *ssid = g_object_get_data(G_OBJECT(button), "fg-ssid");
    gboolean needs_password = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "fg-needs-password"));
    if (g_object_get_data(G_OBJECT(button), "fg-active")) return;
    if (needs_password) {
        /* Open (or close) the password field under this network. */
        gboolean same = g_strcmp0(password_for, ssid) == 0;
        g_free(password_for);
        password_for = same ? NULL : g_strdup(ssid);
        status_changed();
        return;
    }
    join(ssid, NULL);
}

static void password_go(GtkWidget *widget, gpointer data) {
    (void)widget;
    GtkEntry *entry = data;
    const char *text = gtk_entry_get_text(entry);
    if (strlen(text) < 8) {
        g_free(join_error); g_free(join_error_for);
        join_error = g_strdup("Wi-Fi passwords have at least 8 characters.");
        join_error_for = g_strdup(password_for);
        gtk_widget_grab_focus(GTK_WIDGET(entry));
        GtkWidget *error = g_object_get_data(G_OBJECT(entry), "fg-error");
        if (error) {
            gtk_label_set_text(GTK_LABEL(error), join_error);
            gtk_widget_show(error);
        }
        return;
    }
    g_autofree char *ssid = g_strdup(password_for);
    g_autofree char *password = g_strdup(text);
    gtk_window_set_focus(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(entry))), NULL);
    join(ssid, password);
}

static void reveal_password(GtkEntry *entry, GtkEntryIconPosition position, GdkEvent *event, gpointer data) {
    (void)position; (void)event; (void)data;
    gboolean shown = !gtk_entry_get_visibility(entry);
    gtk_entry_set_visibility(entry, shown);
    gtk_entry_set_icon_from_icon_name(entry, GTK_ENTRY_ICON_SECONDARY,
                                      shown ? "view-conceal-symbolic" : "view-reveal-symbolic");
}

static void disconnect_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    nm_client_deactivate_connection_finish(NM_CLIENT(source), result, NULL);
    soon();
}

static void deactivate_clicked(GtkButton *button, gpointer data) {
    (void)button;
    nm_client_deactivate_connection_async(client, data, NULL, disconnect_done, NULL);
}

static int by_strength(gconstpointer a, gconstpointer b) {
    NMAccessPoint *x = *(NMAccessPoint *const *)a, *y = *(NMAccessPoint *const *)b;
    return (int)nm_access_point_get_strength(y) - (int)nm_access_point_get_strength(x);
}

static void scan_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    nm_device_wifi_request_scan_finish(NM_DEVICE_WIFI(source), result, NULL);
}

static void wifi_menu(GtkWidget *box, gpointer data) {
    (void)data;
    NMDevice *d = first_device(NM_DEVICE_TYPE_WIFI);
    if (!d || !nm_client_wireless_get_enabled(client)) {
        status_menu_heading(box, "Wi-Fi is off");
        status_menu_settings(box, "Wi-Fi Settings", "wifi");
        return;
    }
    if (g_get_monotonic_time() - last_scan > 15 * G_USEC_PER_SEC) {
        last_scan = g_get_monotonic_time();
        nm_device_wifi_request_scan_async(NM_DEVICE_WIFI(d), NULL, scan_done, NULL);
    }
    NMAccessPoint *current = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(d));
    g_autofree char *current_ssid = ssid_of(current);
    if (current) {
        /* Quick connection details for the network in use. */
        g_autofree char *signal = g_strdup_printf("%u%%", nm_access_point_get_strength(current));
        status_menu_info(box, "Signal", signal);
        guint32 bitrate = nm_device_wifi_get_bitrate(NM_DEVICE_WIFI(d));
        if (bitrate) {
            g_autofree char *speed = g_strdup_printf("%u Mb/s", bitrate / 1000);
            status_menu_info(box, "Speed", speed);
        }
        guint32 freq = nm_access_point_get_frequency(current);
        if (freq) status_menu_info(box, "Band", freq > 5900 ? "6 GHz" : freq > 4900 ? "5 GHz" : "2.4 GHz");
        if (address(d, FALSE)) status_menu_info(box, "IPv4 address", address(d, FALSE));
        if (address(d, TRUE)) status_menu_info(box, "IPv6 address", address(d, TRUE));
    }
    status_menu_heading(box, "NETWORKS");
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 280);
    status_style(scroll, "fg-qs-scroll");
    GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_add(GTK_CONTAINER(scroll), list);
    gtk_box_pack_start(GTK_BOX(box), scroll, FALSE, FALSE, 0);
    const GPtrArray *aps = nm_device_wifi_get_access_points(NM_DEVICE_WIFI(d));
    g_autoptr(GPtrArray) sorted = g_ptr_array_new();
    for (guint i = 0; aps && i < aps->len; i++) g_ptr_array_add(sorted, g_ptr_array_index(aps, i));
    g_ptr_array_sort(sorted, by_strength);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (current_ssid) g_hash_table_add(seen, g_strdup(current_ssid));
    /* The network in use first, then saved ones, then the rest by strength. */
    GPtrArray *order[3] = {g_ptr_array_new(), g_ptr_array_new(), g_ptr_array_new()};
    if (current) g_ptr_array_add(order[0], current);
    for (guint i = 0; i < sorted->len; i++) {
        NMAccessPoint *ap = g_ptr_array_index(sorted, i);
        g_autofree char *ssid = ssid_of(ap);
        if (!ssid || !*ssid || g_hash_table_contains(seen, ssid)) continue;
        g_hash_table_add(seen, g_strdup(ssid));
        g_ptr_array_add(order[saved_for(d, ap) ? 1 : 2], ap);
    }
    int shown = 0;
    for (int group = 0; group < 3; group++) {
        for (guint i = 0; i < order[group]->len && shown < 14; i++, shown++) {
            NMAccessPoint *ap = g_ptr_array_index(order[group], i);
            g_autofree char *ssid = ssid_of(ap);
            gboolean active = ap == current, saved = group < 2, locked = secured(ap);
            const char *detail = active ? "Connected"
                               : g_strcmp0(connecting_to, ssid) == 0 ? "Connecting…"
                               : saved ? "Saved" : locked ? "Secured" : "Open";
            GtkWidget *row = status_menu_row(list, signal_icon(nm_access_point_get_strength(ap)), ssid ? ssid : "",
                                             detail, active);
            if (locked && !active) {
                GtkWidget *line = g_object_get_data(G_OBJECT(row), "fg-line");
                GtkWidget *lock = gtk_image_new_from_icon_name("channel-secure-symbolic", GTK_ICON_SIZE_MENU);
                gtk_image_set_pixel_size(GTK_IMAGE(lock), 12);
                status_style(lock, "fg-qs-detail");
                gtk_box_pack_end(GTK_BOX(line), lock, FALSE, FALSE, 0);
            }
            g_object_set_data_full(G_OBJECT(row), "fg-ssid", g_strdup(ssid), g_free);
            g_object_set_data(G_OBJECT(row), "fg-needs-password", GINT_TO_POINTER(locked && !saved));
            if (active) g_object_set_data(G_OBJECT(row), "fg-active", GINT_TO_POINTER(1));
            g_signal_connect(row, "clicked", G_CALLBACK(network_clicked), NULL);
            gboolean asking = locked && !saved && g_strcmp0(password_for, ssid) == 0;
            if (asking) {
                GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
                status_style(line, "fg-qs-password");
                GtkWidget *entry = gtk_entry_new();
                gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
                gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
                gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Password");
                gtk_entry_set_icon_from_icon_name(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "view-reveal-symbolic");
                gtk_entry_set_icon_tooltip_text(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "Show password");
                g_signal_connect(entry, "icon-press", G_CALLBACK(reveal_password), NULL);
                g_autofree char *name = g_strdup_printf("Password for %s", ssid);
                atk_object_set_name(gtk_widget_get_accessible(entry), name);
                gtk_box_pack_start(GTK_BOX(line), entry, TRUE, TRUE, 0);
                GtkWidget *go = gtk_button_new_with_label("Connect");
                status_style(go, "fg-qs-connect");
                gtk_box_pack_start(GTK_BOX(line), go, FALSE, FALSE, 0);
                g_signal_connect(entry, "activate", G_CALLBACK(password_go), entry);
                g_signal_connect(go, "clicked", G_CALLBACK(password_go), entry);
                gtk_box_pack_start(GTK_BOX(list), line, FALSE, FALSE, 0);
                GtkWidget *error = gtk_label_new(NULL);
                status_style(error, "fg-qs-error");
                gtk_label_set_xalign(GTK_LABEL(error), 0);
                gtk_label_set_line_wrap(GTK_LABEL(error), TRUE);
                gtk_label_set_max_width_chars(GTK_LABEL(error), 40);
                gtk_widget_set_no_show_all(error, TRUE);
                gtk_box_pack_start(GTK_BOX(list), error, FALSE, FALSE, 0);
                g_object_set_data(G_OBJECT(entry), "fg-error", error);
                g_signal_connect_swapped(entry, "realize", G_CALLBACK(gtk_widget_grab_focus), entry);
            }
            if (join_error && g_strcmp0(join_error_for, ssid) == 0) {
                GtkWidget *error = gtk_label_new(join_error);
                status_style(error, "fg-qs-error");
                gtk_label_set_xalign(GTK_LABEL(error), 0);
                gtk_label_set_line_wrap(GTK_LABEL(error), TRUE);
                gtk_label_set_max_width_chars(GTK_LABEL(error), 40);
                gtk_box_pack_start(GTK_BOX(list), error, FALSE, FALSE, 0);
            }
        }
        g_ptr_array_unref(order[group]);
    }
    if (!shown) status_menu_heading(list, "Looking for networks…");
    NMActiveConnection *active = nm_device_get_active_connection(d);
    if (active) {
        status_menu_separator(box);
        GtkWidget *row = status_menu_row(box, "network-wireless-disabled-symbolic", "Disconnect", NULL, FALSE);
        g_signal_connect_data(row, "clicked", G_CALLBACK(deactivate_clicked), g_object_ref(active),
                              (GClosureNotify)(void (*)(void))g_object_unref, 0);
    }
    status_menu_settings(box, "Wi-Fi Settings", "wifi");
}

/* ---- Wired ---- */

static void wired_sync(Pill *pill) {
    NMDevice *d = first_device(NM_DEVICE_TYPE_ETHERNET);
    NMDeviceState state = d ? nm_device_get_state(d) : NM_DEVICE_STATE_UNKNOWN;
    gboolean on = state == NM_DEVICE_STATE_ACTIVATED;
    gboolean cable = d && nm_device_ethernet_get_carrier(NM_DEVICE_ETHERNET(d));
    const char *subtitle = on ? "Connected" : state > NM_DEVICE_STATE_DISCONNECTED && state < NM_DEVICE_STATE_ACTIVATED
                         ? "Connecting…" : !cable ? "Cable unplugged" : "Disconnected";
    status_pill_set(pill, on ? "network-wired-symbolic" : "network-wired-disconnected-symbolic", "Wired", subtitle,
                    on, d != NULL);
}

static void device_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    nm_device_disconnect_finish(NM_DEVICE(source), result, NULL);
    soon();
}

static void wired_activated(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    NMActiveConnection *active = nm_client_activate_connection_finish(NM_CLIENT(source), result, NULL);
    g_clear_object(&active);
    soon();
}

static void wired_toggle(Pill *pill) {
    NMDevice *d = first_device(NM_DEVICE_TYPE_ETHERNET);
    if (!d) return;
    if (pill->active) nm_device_disconnect_async(d, NULL, device_done, NULL);
    else nm_client_activate_connection_async(client, NULL, d, NULL, NULL, wired_activated, NULL);
}

static void wired_menu(GtkWidget *box, gpointer data) {
    (void)data;
    NMDevice *d = first_device(NM_DEVICE_TYPE_ETHERNET);
    if (!d) return;
    status_menu_info(box, "Interface", nm_device_get_iface(d));
    guint32 speed = nm_device_ethernet_get_speed(NM_DEVICE_ETHERNET(d));
    if (speed) {
        g_autofree char *text = speed >= 1000 ? g_strdup_printf("%u Gb/s", speed / 1000) : g_strdup_printf("%u Mb/s", speed);
        status_menu_info(box, "Speed", text);
    }
    if (address(d, FALSE)) status_menu_info(box, "IPv4 address", address(d, FALSE));
    if (address(d, TRUE)) status_menu_info(box, "IPv6 address", address(d, TRUE));
    NMIPConfig *config = nm_device_get_ip4_config(d);
    const char *gateway = config ? nm_ip_config_get_gateway(config) : NULL;
    if (gateway && *gateway) status_menu_info(box, "Gateway", gateway);
    const char *const *dns = config ? nm_ip_config_get_nameservers(config) : NULL;
    if (dns && dns[0]) {
        g_autofree char *servers = g_strjoinv(", ", (char **)dns);
        status_menu_info(box, "DNS", servers);
    }
    const char *hw = nm_device_get_hw_address(d);
    if (hw) status_menu_info(box, "Hardware address", hw);
    status_menu_settings(box, "Network Settings", "network");
}

/* ---- VPN ---- */

static GPtrArray *vpn_profiles(void) {
    GPtrArray *list = g_ptr_array_new();
    const GPtrArray *all = client ? nm_client_get_connections(client) : NULL;
    for (guint i = 0; all && i < all->len; i++)
        if (is_vpn(g_ptr_array_index(all, i))) g_ptr_array_add(list, g_ptr_array_index(all, i));
    return list;
}

static void vpn_sync(Pill *pill) {
    g_autoptr(GPtrArray) profiles = vpn_profiles();
    g_autoptr(GPtrArray) active = active_vpns();
    const char *subtitle = "Off";
    if (active->len == 1) subtitle = nm_active_connection_get_id(g_ptr_array_index(active, 0));
    g_autofree char *many = active->len > 1 ? g_strdup_printf("%u connected", active->len) : NULL;
    status_pill_set(pill, "network-vpn-symbolic", "VPN", many ? many : subtitle, active->len > 0, profiles->len > 0);
}

static void vpn_activated(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    NMActiveConnection *active = nm_client_activate_connection_finish(NM_CLIENT(source), result, &error);
    g_clear_object(&active);
    if (error) {
        g_message("VPN: %s", error->message);
        g_error_free(error);
    }
    soon();
}

static void vpn_toggle(Pill *pill) {
    g_autoptr(GPtrArray) active = active_vpns();
    if (pill->active) {
        for (guint i = 0; i < active->len; i++)
            nm_client_deactivate_connection_async(client, g_ptr_array_index(active, i), NULL, disconnect_done, NULL);
        return;
    }
    /* Turning VPN on brings up the profile used most recently. */
    g_autoptr(GPtrArray) profiles = vpn_profiles();
    NMConnection *best = NULL;
    guint64 newest = 0;
    for (guint i = 0; i < profiles->len; i++) {
        NMConnection *c = g_ptr_array_index(profiles, i);
        NMSettingConnection *s = nm_connection_get_setting_connection(c);
        guint64 stamp = s ? nm_setting_connection_get_timestamp(s) : 0;
        if (!best || stamp > newest) {
            best = c;
            newest = stamp;
        }
    }
    if (best) nm_client_activate_connection_async(client, best, NULL, NULL, NULL, vpn_activated, NULL);
}

static void vpn_row(GtkButton *button, gpointer data) {
    (void)data;
    const char *uuid = g_object_get_data(G_OBJECT(button), "fg-uuid");
    g_autoptr(GPtrArray) active = active_vpns();
    for (guint i = 0; i < active->len; i++) {
        NMActiveConnection *a = g_ptr_array_index(active, i);
        if (g_strcmp0(nm_active_connection_get_uuid(a), uuid) == 0) {
            nm_client_deactivate_connection_async(client, a, NULL, disconnect_done, NULL);
            return;
        }
    }
    NMRemoteConnection *c = nm_client_get_connection_by_uuid(client, uuid);
    if (c) nm_client_activate_connection_async(client, NM_CONNECTION(c), NULL, NULL, NULL, vpn_activated, NULL);
}

static void vpn_menu(GtkWidget *box, gpointer data) {
    (void)data;
    g_autoptr(GPtrArray) profiles = vpn_profiles();
    g_autoptr(GPtrArray) active = active_vpns();
    for (guint i = 0; i < profiles->len; i++) {
        NMConnection *c = g_ptr_array_index(profiles, i);
        NMActiveConnection *on = NULL;
        for (guint k = 0; k < active->len; k++)
            if (g_strcmp0(nm_active_connection_get_uuid(g_ptr_array_index(active, k)), nm_connection_get_uuid(c)) == 0)
                on = g_ptr_array_index(active, k);
        const char *detail = !on ? (g_strcmp0(nm_connection_get_connection_type(c), NM_SETTING_WIREGUARD_SETTING_NAME) == 0
                                    ? "WireGuard" : "VPN")
                           : nm_active_connection_get_state(on) == NM_ACTIVE_CONNECTION_STATE_ACTIVATED ? "Connected"
                           : "Connecting…";
        GtkWidget *row = status_menu_row(box, "network-vpn-symbolic", nm_connection_get_id(c), detail, on != NULL);
        g_object_set_data_full(G_OBJECT(row), "fg-uuid", g_strdup(nm_connection_get_uuid(c)), g_free);
        g_signal_connect(row, "clicked", G_CALLBACK(vpn_row), NULL);
    }
    status_menu_settings(box, "VPN Settings", "vpn");
}

/* ---- Following NetworkManager ---- */

static gboolean changed_now(gpointer data) {
    (void)data;
    changed_source = 0;
    status_changed();
    return G_SOURCE_REMOVE;
}

static void soon(void) {
    if (!changed_source) changed_source = g_timeout_add(150, changed_now, NULL);
}

static void on_change(void) {
    soon();
}

static void hook_access_point(NMDevice *d) {
    NMAccessPoint *ap = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(d));
    if (ap && !g_object_get_data(G_OBJECT(ap), "fg-hooked")) {
        g_object_set_data(G_OBJECT(ap), "fg-hooked", GINT_TO_POINTER(1));
        g_signal_connect(ap, "notify::strength", G_CALLBACK(on_change), NULL);
    }
}

static void active_ap_changed(NMDevice *d, GParamSpec *spec, gpointer data) {
    (void)spec; (void)data;
    hook_access_point(d);
    soon();
}

static void hook_devices(void) {
    const GPtrArray *all = nm_client_get_devices(client);
    for (guint i = 0; all && i < all->len; i++) {
        NMDevice *d = g_ptr_array_index(all, i);
        if (g_object_get_data(G_OBJECT(d), "fg-hooked")) continue;
        g_object_set_data(G_OBJECT(d), "fg-hooked", GINT_TO_POINTER(1));
        g_signal_connect(d, "state-changed", G_CALLBACK(on_change), NULL);
        g_signal_connect(d, "notify::ip4-config", G_CALLBACK(on_change), NULL);
        if (NM_IS_DEVICE_WIFI(d)) {
            g_signal_connect(d, "notify::active-access-point", G_CALLBACK(active_ap_changed), NULL);
            g_signal_connect(d, "access-point-added", G_CALLBACK(on_change), NULL);
            g_signal_connect(d, "access-point-removed", G_CALLBACK(on_change), NULL);
            hook_access_point(d);
        }
        if (NM_IS_DEVICE_ETHERNET(d)) g_signal_connect(d, "notify::carrier", G_CALLBACK(on_change), NULL);
    }
}

static void devices_changed(void) {
    hook_devices();
    soon();
}

/* ---- The session's Wi-Fi password agent ---- */

typedef struct {
    NMSecretAgentOld parent;
} FgShellAgent;
typedef struct {
    NMSecretAgentOldClass parent;
} FgShellAgentClass;
G_DEFINE_TYPE(FgShellAgent, fg_shell_agent, NM_TYPE_SECRET_AGENT_OLD)

typedef struct {
    NMSecretAgentOld *agent;
    NMConnection *connection;
    NMSecretAgentOldGetSecretsFunc callback;
    gpointer data;
    GtkWidget *entry, *dialog;
    char *path;
} Ask;

static GPtrArray *asks;

static void ask_answer(GtkDialog *dialog, int response, Ask *ask) {
    const char *password = gtk_entry_get_text(GTK_ENTRY(ask->entry));
    if (response == GTK_RESPONSE_ACCEPT && *password) {
        GVariantBuilder security, all;
        g_variant_builder_init(&security, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&security, "{sv}", NM_SETTING_WIRELESS_SECURITY_PSK, g_variant_new_string(password));
        g_variant_builder_init(&all, NM_VARIANT_TYPE_CONNECTION);
        g_variant_builder_add(&all, "{sa{sv}}", NM_SETTING_WIRELESS_SECURITY_SETTING_NAME, &security);
        GVariant *secrets = g_variant_ref_sink(g_variant_builder_end(&all));
        ask->callback(ask->agent, ask->connection, secrets, NULL, ask->data);
        g_variant_unref(secrets);
    } else if (response != GTK_RESPONSE_NONE) {
        GError *error = g_error_new_literal(NM_SECRET_AGENT_ERROR, NM_SECRET_AGENT_ERROR_USER_CANCELED,
                                            "The password request was cancelled");
        ask->callback(ask->agent, ask->connection, NULL, error, ask->data);
        g_error_free(error);
    }
    g_ptr_array_remove(asks, ask);
    gtk_widget_destroy(GTK_WIDGET(dialog));
    g_object_unref(ask->connection);
    g_free(ask->path);
    g_free(ask);
}

static void agent_get_secrets(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                              const char *setting, const char **hints, NMSecretAgentGetSecretsFlags flags,
                              NMSecretAgentOldGetSecretsFunc callback, gpointer data) {
    (void)hints;
    NMSettingWireless *wireless = nm_connection_get_setting_wireless(connection);
    if (!wireless || g_strcmp0(setting, NM_SETTING_WIRELESS_SECURITY_SETTING_NAME) != 0 ||
        !(flags & NM_SECRET_AGENT_GET_SECRETS_FLAG_ALLOW_INTERACTION)) {
        GError *error = g_error_new_literal(NM_SECRET_AGENT_ERROR, NM_SECRET_AGENT_ERROR_NO_SECRETS,
                                            "Stillo asks only for Wi-Fi passwords");
        callback(agent, connection, NULL, error, data);
        g_error_free(error);
        return;
    }
    GBytes *ssid = nm_setting_wireless_get_ssid(wireless);
    g_autofree char *name = ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid))
                                 : g_strdup(nm_connection_get_id(connection));
    Ask *ask = g_new0(Ask, 1);
    ask->agent = agent;
    ask->connection = g_object_ref(connection);
    ask->callback = callback;
    ask->data = data;
    ask->path = g_strdup(path);
    ask->dialog = gtk_dialog_new_with_buttons("Wi-Fi Password", NULL, 0, "_Cancel", GTK_RESPONSE_CANCEL,
                                              "C_onnect", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(ask->dialog), GTK_RESPONSE_ACCEPT);
    gtk_window_set_keep_above(GTK_WINDOW(ask->dialog), TRUE);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 18);
    g_autofree char *detail = flags & NM_SECRET_AGENT_GET_SECRETS_FLAG_REQUEST_NEW
        ? g_strdup_printf("The password for “%s” was not accepted. Enter it again.", name)
        : g_strdup_printf("Enter the password for “%s”.", name);
    GtkWidget *text = gtk_label_new(detail);
    gtk_label_set_line_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    ask->entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(ask->entry), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(ask->entry), GTK_INPUT_PURPOSE_PASSWORD);
    gtk_entry_set_activates_default(GTK_ENTRY(ask->entry), TRUE);
    atk_object_set_name(gtk_widget_get_accessible(ask->entry), "Password");
    GtkWidget *show = gtk_check_button_new_with_label("Show password");
    g_object_bind_property(show, "active", ask->entry, "visibility", G_BINDING_DEFAULT);
    gtk_box_pack_start(GTK_BOX(box), text, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), ask->entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), show, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(ask->dialog))), box);
    g_signal_connect(ask->dialog, "response", G_CALLBACK(ask_answer), ask);
    g_ptr_array_add(asks, ask);
    gtk_widget_show_all(ask->dialog);
    gtk_window_present(GTK_WINDOW(ask->dialog));
}

static void agent_cancel(NMSecretAgentOld *agent, const char *path, const char *setting) {
    (void)agent; (void)setting;
    for (guint i = 0; i < asks->len; i++) {
        Ask *ask = g_ptr_array_index(asks, i);
        if (g_strcmp0(ask->path, path) == 0) {
            /* NetworkManager gave up: close the prompt without answering again. */
            gtk_dialog_response(GTK_DIALOG(ask->dialog), GTK_RESPONSE_NONE);
            return;
        }
    }
}

static void agent_save(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                       NMSecretAgentOldSaveSecretsFunc callback, gpointer data) {
    (void)path;
    callback(agent, connection, NULL, data); /* NetworkManager keeps system-owned secrets itself */
}

static void agent_delete(NMSecretAgentOld *agent, NMConnection *connection, const char *path,
                         NMSecretAgentOldDeleteSecretsFunc callback, gpointer data) {
    (void)path;
    callback(agent, connection, NULL, data);
}

static void fg_shell_agent_init(FgShellAgent *agent) { (void)agent; }

static void fg_shell_agent_class_init(FgShellAgentClass *klass) {
    NMSecretAgentOldClass *agent = NM_SECRET_AGENT_OLD_CLASS(klass);
    agent->get_secrets = agent_get_secrets;
    agent->cancel_get_secrets = agent_cancel;
    agent->save_secrets = agent_save;
    agent->delete_secrets = agent_delete;
}

static void agent_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    if (!g_async_initable_init_finish(G_ASYNC_INITABLE(source), result, &error)) {
        g_message("Wi-Fi password agent: %s", error->message);
        g_error_free(error);
    }
}

static void client_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    GError *error = NULL;
    client = nm_client_new_finish(result, &error);
    if (!client) {
        g_message("NetworkManager is unavailable: %s", error->message);
        g_error_free(error);
        return;
    }
    const char *signals[] = {"notify::nm-running", "notify::active-connections", "notify::connections",
                             "notify::wireless-enabled", "notify::primary-connection", "notify::state"};
    for (guint i = 0; i < G_N_ELEMENTS(signals); i++) g_signal_connect(client, signals[i], G_CALLBACK(on_change), NULL);
    g_signal_connect(client, "notify::devices", G_CALLBACK(devices_changed), NULL);
    hook_devices();
    if (fg_stillo_session()) {
        asks = g_ptr_array_new();
        GObject *agent = g_object_new(fg_shell_agent_get_type(), NM_SECRET_AGENT_OLD_IDENTIFIER, "org.stillo.Shell",
                                      NM_SECRET_AGENT_OLD_AUTO_REGISTER, TRUE, NULL);
        g_async_initable_init_async(G_ASYNC_INITABLE(agent), G_PRIORITY_DEFAULT, NULL, agent_ready, NULL);
    }
    status_changed();
}

void status_network_init(void) {
    wifi_pill.sync = wifi_sync;
    wifi_pill.toggle = wifi_toggle;
    wifi_pill.menu = wifi_menu;
    status_pill_register(&wifi_pill);
    wired_pill.sync = wired_sync;
    wired_pill.toggle = wired_toggle;
    wired_pill.menu = wired_menu;
    status_pill_register(&wired_pill);
    vpn_pill.sync = vpn_sync;
    vpn_pill.toggle = vpn_toggle;
    vpn_pill.menu = vpn_menu;
    status_pill_register(&vpn_pill);
    nm_client_new_async(NULL, client_ready, NULL);
}
