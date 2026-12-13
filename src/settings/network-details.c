#include "network.h"
#include <arpa/inet.h>
#include <net/ethernet.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

/* One connection's details, and its subpages: what GNOME's network panel and nm-connection-editor offer,
 * in the Sound page's style. The details page shows what NetworkManager reports and changes the everyday
 * switches at once; each subpage edits a copy of the connection and saves it with Apply. */

typedef enum { SUB_NONE, SUB_SECURITY, SUB_IDENTITY, SUB_IPV4, SUB_IPV6, SUB_VPN } Sub;

static Sub shown;               /* the subpage shown, SUB_NONE for the details themselves */
static char *shown_uuid;        /* the connection the subpage belongs to */
static NMConnection *with_secrets; /* that connection with its secrets, once NetworkManager gave them */
static gboolean secrets_asked;
static guint secrets_waiting;

/* The subpage's editor. */
static struct {
    char *uuid;
    gboolean dirty;
    GtkWidget *apply, *revert, *status;
    gboolean (*fill)(NMConnection *copy, GString *problem);
} ed;

static gboolean proxy_open;

/* Subpages hold what the person is typing: NetworkManager's frequent updates (scans, device states) do not
 * rebuild them. They are rebuilt when their secrets arrive and after Apply. */
gboolean fg_nm_editing(void) {
    return ed.dirty || shown != SUB_NONE || proxy_open;
}

static void forget_secrets(void) {
    g_clear_object(&with_secrets);
    secrets_asked = FALSE;
}

static void drop_editor(void) {
    ed.dirty = FALSE;
    ed.apply = ed.revert = ed.status = NULL;
    ed.fill = NULL;
    g_clear_pointer(&ed.uuid, g_free);
}

void fg_nm_details_reset(void) {
    shown = SUB_NONE;
    proxy_open = FALSE;
    g_clear_pointer(&shown_uuid, g_free);
    forget_secrets();
    drop_editor();
}

/* ---- Small building blocks ---- */

static void touched(void) {
    if (!ed.apply)
        return;
    ed.dirty = TRUE;
    gtk_widget_set_sensitive(ed.apply, TRUE);
    gtk_widget_set_sensitive(ed.revert, TRUE);
    gtk_widget_hide(ed.status);
}
static void touched_widget(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    touched();
}
static void touched_notify(GObject *o, GParamSpec *p, gpointer data) {
    (void)o;
    (void)p;
    (void)data;
    touched();
}
static GtkWidget *watch(GtkWidget *w) {
    if (GTK_IS_SWITCH(w))
        g_signal_connect(w, "notify::active", G_CALLBACK(touched_notify), NULL);
    else if (GTK_IS_TOGGLE_BUTTON(w))
        g_signal_connect(w, "toggled", G_CALLBACK(touched_widget), NULL);
    else if (GTK_IS_SPIN_BUTTON(w))
        g_signal_connect(w, "value-changed", G_CALLBACK(touched_widget), NULL);
    else if (GTK_IS_ENTRY(w))
        g_signal_connect(w, "changed", G_CALLBACK(touched_widget), NULL);
    else if (GTK_IS_COMBO_BOX(w))
        g_signal_connect(w, "changed", G_CALLBACK(touched_widget), NULL);
    else if (GTK_IS_FILE_CHOOSER_BUTTON(w))
        g_signal_connect(w, "file-set", G_CALLBACK(touched_widget), NULL);
    return w;
}

static GtkWidget *entry(const char *name, const char *text, const char *placeholder) {
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(e), text ? text : "");
    if (placeholder)
        gtk_entry_set_placeholder_text(GTK_ENTRY(e), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(e), 24);
    atk_object_set_name(gtk_widget_get_accessible(e), name);
    return watch(e);
}

static void reveal(GtkEntry *e, GtkEntryIconPosition position, GdkEvent *event, gpointer data) {
    (void)position;
    (void)event;
    (void)data;
    gboolean show = !gtk_entry_get_visibility(e);
    gtk_entry_set_visibility(e, show);
    gtk_entry_set_icon_from_icon_name(e, GTK_ENTRY_ICON_SECONDARY, show ? "view-conceal-symbolic" : "view-reveal-symbolic");
    gtk_entry_set_icon_tooltip_text(e, GTK_ENTRY_ICON_SECONDARY, show ? "Hide password" : "Show password");
}
/* A password field with an eye that shows what it holds. */
static GtkWidget *secret_entry(const char *name, const char *text, const char *placeholder) {
    GtkWidget *e = entry(name, text, placeholder);
    gtk_entry_set_visibility(GTK_ENTRY(e), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(e), GTK_INPUT_PURPOSE_PASSWORD);
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(e), GTK_ENTRY_ICON_SECONDARY, "view-reveal-symbolic");
    gtk_entry_set_icon_tooltip_text(GTK_ENTRY(e), GTK_ENTRY_ICON_SECONDARY, "Show password");
    g_signal_connect(e, "icon-press", G_CALLBACK(reveal), NULL);
    return e;
}

static const char *text_of(GtkWidget *e) {
    return gtk_entry_get_text(GTK_ENTRY(e));
}
static char *trimmed(GtkWidget *e) {
    return g_strstrip(g_strdup(text_of(e)));
}

typedef struct {
    const char *id, *label;
} Choice;

static GtkWidget *choices(const char *name, const Choice *list, guint n, const char *active) {
    GtkWidget *c = gtk_combo_box_text_new();
    gboolean found = FALSE;
    for (guint i = 0; i < n; i++) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), list[i].id, list[i].label);
        found |= g_strcmp0(list[i].id, active) == 0;
    }
    if (active && !found)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), active, active);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(c), active ? active : list[0].id);
    atk_object_set_name(gtk_widget_get_accessible(c), name);
    return watch(c);
}
static const char *chosen(GtkWidget *c) {
    return gtk_combo_box_get_active_id(GTK_COMBO_BOX(c));
}

static GtkWidget *toggle(const char *name, gboolean on) {
    GtkWidget *s = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(s), on);
    atk_object_set_name(gtk_widget_get_accessible(s), name);
    return watch(s);
}

/* 0 reads "Automatic" in a spin button. */
static gboolean zero_reads(GtkSpinButton *spin, gpointer data) {
    if (gtk_spin_button_get_value_as_int(spin) != 0)
        return FALSE;
    gtk_entry_set_text(GTK_ENTRY(spin), data);
    return TRUE;
}
static gint zero_parses(GtkSpinButton *spin, gdouble *value, gpointer data) {
    const char *text = gtk_entry_get_text(GTK_ENTRY(spin));
    if (g_ascii_strcasecmp(text, data) == 0 || !*text) {
        *value = 0;
        return TRUE;
    }
    return FALSE;
}
static GtkWidget *number(const char *name, int value, int max, const char *zero) {
    GtkWidget *s = gtk_spin_button_new_with_range(0, max, 1);
    gtk_entry_set_width_chars(GTK_ENTRY(s), 10);
    if (zero) {
        g_signal_connect(s, "output", G_CALLBACK(zero_reads), (gpointer)zero);
        g_signal_connect(s, "input", G_CALLBACK(zero_parses), (gpointer)zero);
    }
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(s), value);
    if (value == 0 && zero)
        gtk_entry_set_text(GTK_ENTRY(s), zero);
    atk_object_set_name(gtk_widget_get_accessible(s), name);
    return watch(s);
}

static GtkWidget *file_button(const char *name, const char *path) {
    GtkWidget *b = gtk_file_chooser_button_new(name, GTK_FILE_CHOOSER_ACTION_OPEN);
    gtk_file_chooser_button_set_width_chars(GTK_FILE_CHOOSER_BUTTON(b), 18);
    if (path)
        gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(b), path);
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Certificates and keys");
    const char *patterns[] = {"*.pem", "*.crt", "*.cer", "*.der", "*.key", "*.p12", "*.pfx"};
    for (guint i = 0; i < G_N_ELEMENTS(patterns); i++)
        gtk_file_filter_add_pattern(filter, patterns[i]);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(b), filter);
    GtkFileFilter *all = gtk_file_filter_new();
    gtk_file_filter_set_name(all, "All files");
    gtk_file_filter_add_pattern(all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(b), all);
    atk_object_set_name(gtk_widget_get_accessible(b), name);
    return watch(b);
}

/* The last row fg_row added to a card. */
static GtkWidget *last_row(GtkWidget *card) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(card));
    GtkWidget *row = rows ? g_list_last(rows)->data : NULL;
    g_list_free(rows);
    return row;
}
static GtkWidget *row(GtkWidget *card, const char *title, const char *detail, GtkWidget *control) {
    fg_row(card, title, detail, control);
    return last_row(card);
}

/* Shows or hides a widget now and keeps the page's show_all from showing it again. A row takes its
 * separator with it. */
static void vis(GtkWidget *w, gboolean on) {
    if (!w)
        return;
    gtk_widget_set_no_show_all(w, FALSE);
    if (on)
        gtk_widget_show_all(w);
    else
        gtk_widget_hide(w);
    gtk_widget_set_no_show_all(w, TRUE);
}
static void vis_row(GtkWidget *row, gboolean on) {
    GtkWidget *card = row ? gtk_widget_get_parent(row) : NULL;
    if (!card)
        return;
    GList *rows = gtk_container_get_children(GTK_CONTAINER(card));
    GList *self = g_list_find(rows, row);
    if (self && self->prev && GTK_IS_SEPARATOR(self->prev->data))
        vis(self->prev->data, on);
    else if (self && !self->prev && self->next && GTK_IS_SEPARATOR(self->next->data))
        vis(self->next->data, on);
    g_list_free(rows);
    vis(row, on);
}
static void vis_group(GtkWidget *card, gboolean on) {
    vis(gtk_widget_get_parent(card), on);
}

static GtkWidget *value(const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_selectable(GTK_LABEL(l), TRUE);
    gtk_label_set_xalign(GTK_LABEL(l), 1);
    gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_RIGHT);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 40);
    gtk_widget_set_can_focus(l, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-value");
    return l;
}
static void info(GtkWidget *card, const char *title, const char *text) {
    if (text && *text)
        fg_row(card, title, NULL, value(text));
}

static void hint(GtkWidget *body, const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-group-hint");
    gtk_widget_set_margin_start(l, 6);
    gtk_box_pack_start(GTK_BOX(body), l, FALSE, FALSE, 0);
}

/* ---- Saving ---- */

static void committed(GObject *obj, GAsyncResult *res, gpointer data) {
    (void)data;
    GError *error = NULL;
    GVariant *out = nm_remote_connection_update2_finish(NM_REMOTE_CONNECTION(obj), res, &error);
    if (out)
        g_variant_unref(out);
    if (error) {
        g_autofree char *message = g_strdup_printf("The changes were not saved: %s", error->message);
        fg_error(message);
        g_error_free(error);
    }
    forget_secrets(); /* read them again with what was saved */
    fg_refresh_later();
}
static void save(NMRemoteConnection *remote, NMConnection *copy) {
    GVariant *settings = nm_connection_to_dbus(copy, NM_CONNECTION_SERIALIZE_ALL);
    nm_remote_connection_update2(remote, settings, NM_SETTINGS_UPDATE2_FLAG_TO_DISK, NULL, NULL, committed, NULL);
}
static NMConnection *copy_of(NMRemoteConnection *remote, gboolean secrets) {
    NMConnection *copy = nm_simple_connection_new_clone(NM_CONNECTION(remote));
    if (secrets && with_secrets && g_strcmp0(nm_connection_get_uuid(with_secrets), nm_connection_get_uuid(copy)) == 0) {
        g_autoptr(GVariant) all = nm_connection_to_dbus(with_secrets, NM_CONNECTION_SERIALIZE_WITH_SECRETS);
        GVariantIter iter;
        const char *name;
        GVariant *setting;
        g_variant_iter_init(&iter, all);
        while (g_variant_iter_next(&iter, "{&s@a{sv}}", &name, &setting)) {
            if (nm_connection_get_setting_by_name(copy, name)) {
                GVariantBuilder one;
                g_variant_builder_init(&one, NM_VARIANT_TYPE_CONNECTION);
                g_variant_builder_add(&one, "{s@a{sv}}", name, setting);
                g_autoptr(GVariant) only = g_variant_ref_sink(g_variant_builder_end(&one));
                nm_connection_update_secrets(copy, name, only, NULL);
            }
            g_variant_unref(setting);
        }
    }
    return copy;
}

static void problem_shown(const char *text) {
    gtk_label_set_text(GTK_LABEL(ed.status), text);
    gtk_widget_show(ed.status);
}
static void apply(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    NMRemoteConnection *remote = ed.uuid ? nm_client_get_connection_by_uuid(fg_nm, ed.uuid) : NULL;
    if (!remote || !ed.fill)
        return;
    g_autoptr(NMConnection) copy = copy_of(remote, TRUE);
    g_autoptr(GString) problem = g_string_new(NULL);
    GError *error = NULL;
    if (!ed.fill(copy, problem)) {
        problem_shown(problem->len ? problem->str : "These settings cannot be saved.");
        return;
    }
    if (!nm_connection_verify(copy, &error)) {
        problem_shown(error->message);
        g_error_free(error);
        return;
    }
    ed.dirty = FALSE;
    gtk_widget_set_sensitive(ed.apply, FALSE);
    gtk_widget_set_sensitive(ed.revert, FALSE);
    save(remote, copy);
}
static void revert(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    ed.dirty = FALSE;
    fg_rebuild();
}
static void apply_bar(GtkWidget *body, NMConnection *p, gboolean (*fill)(NMConnection *, GString *)) {
    g_free(ed.uuid);
    ed.uuid = g_strdup(nm_connection_get_uuid(p));
    ed.fill = fill;
    ed.dirty = FALSE;
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(bar, 6);
    ed.status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(ed.status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(ed.status), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(ed.status), "error");
    gtk_widget_set_no_show_all(ed.status, TRUE);
    gtk_box_pack_start(GTK_BOX(bar), ed.status, TRUE, TRUE, 0);
    ed.apply = gtk_button_new_with_label("Apply");
    gtk_style_context_add_class(gtk_widget_get_style_context(ed.apply), "suggested-action");
    ed.revert = gtk_button_new_with_label("Revert");
    gtk_widget_set_sensitive(ed.apply, FALSE);
    gtk_widget_set_sensitive(ed.revert, FALSE);
    g_signal_connect(ed.apply, "clicked", G_CALLBACK(apply), NULL);
    g_signal_connect(ed.revert, "clicked", G_CALLBACK(revert), NULL);
    gtk_box_pack_end(GTK_BOX(bar), ed.apply, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), ed.revert, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), bar, FALSE, FALSE, 0);
}

/* ---- Secrets: read once a subpage that shows them opens ---- */

static void got_secrets(GObject *obj, GAsyncResult *res, gpointer data) {
    char *setting = data;
    GError *error = NULL;
    GVariant *secrets = nm_remote_connection_get_secrets_finish(NM_REMOTE_CONNECTION(obj), res, &error);
    if (secrets && with_secrets && g_strcmp0(nm_connection_get_uuid(with_secrets),
                                             nm_connection_get_uuid(NM_CONNECTION(obj))) == 0)
        nm_connection_update_secrets(with_secrets, setting, secrets, NULL);
    if (secrets)
        g_variant_unref(secrets);
    g_clear_error(&error); /* without permission the fields just stay empty */
    g_free(setting);
    if (secrets_waiting && --secrets_waiting == 0 && !ed.dirty)
        fg_refresh_later();
}
static void ask_secrets(NMConnection *p) {
    if (!NM_IS_REMOTE_CONNECTION(p))
        return;
    if (with_secrets && g_strcmp0(nm_connection_get_uuid(with_secrets), nm_connection_get_uuid(p)) != 0)
        forget_secrets();
    if (secrets_asked)
        return;
    secrets_asked = TRUE;
    g_clear_object(&with_secrets);
    with_secrets = nm_simple_connection_new_clone(p);
    const char *names[] = {NM_SETTING_WIRELESS_SECURITY_SETTING_NAME, NM_SETTING_802_1X_SETTING_NAME,
                           NM_SETTING_VPN_SETTING_NAME, NM_SETTING_WIREGUARD_SETTING_NAME};
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        if (!nm_connection_get_setting_by_name(p, names[i]))
            continue;
        secrets_waiting++;
        nm_remote_connection_get_secrets_async(NM_REMOTE_CONNECTION(p), names[i], NULL, got_secrets, g_strdup(names[i]));
    }
}
/* The connection to show in a subpage: with its secrets when they have been read. */
static NMConnection *shown_connection(NMConnection *p) {
    if (with_secrets && g_strcmp0(nm_connection_get_uuid(with_secrets), nm_connection_get_uuid(p)) == 0)
        return with_secrets;
    return p;
}
static gboolean secrets_read(NMConnection *p) {
    return secrets_asked && !secrets_waiting && shown_connection(p) != p;
}

/* ---- Descriptions ---- */

static const char *ap_security(NMAccessPoint *ap) {
    NM80211ApSecurityFlags wpa = nm_access_point_get_wpa_flags(ap), rsn = nm_access_point_get_rsn_flags(ap);
    if ((rsn & NM_802_11_AP_SEC_KEY_MGMT_EAP_SUITE_B_192))
        return "WPA3 Enterprise";
    if ((rsn | wpa) & NM_802_11_AP_SEC_KEY_MGMT_802_1X)
        return rsn ? "WPA2 Enterprise" : "WPA Enterprise";
    if ((rsn & NM_802_11_AP_SEC_KEY_MGMT_SAE) && (rsn & NM_802_11_AP_SEC_KEY_MGMT_PSK))
        return "WPA2/WPA3 Personal";
    if (rsn & NM_802_11_AP_SEC_KEY_MGMT_SAE)
        return "WPA3 Personal";
    if (rsn & NM_802_11_AP_SEC_KEY_MGMT_OWE)
        return "Enhanced Open";
    if (rsn & NM_802_11_AP_SEC_KEY_MGMT_PSK)
        return wpa ? "WPA/WPA2 Personal" : "WPA2 Personal";
    if (wpa)
        return "WPA Personal";
    if (nm_access_point_get_flags(ap) & NM_802_11_AP_FLAGS_PRIVACY)
        return "WEP";
    return "None";
}

static const Choice wifi_security[] = {
    {"none", "None"},
    {"owe", "Enhanced Open"},
    {"wpa-psk", "WPA/WPA2 Personal"},
    {"sae", "WPA3 Personal"},
    {"wpa-eap", "WPA/WPA2 Enterprise"},
    {"wpa-eap-suite-b-192", "WPA3 Enterprise"},
};
static const char *wifi_mode(NMConnection *c) {
    NMSettingWirelessSecurity *s = nm_connection_get_setting_wireless_security(c);
    const char *k = s ? nm_setting_wireless_security_get_key_mgmt(s) : NULL;
    if (!k)
        return "none";
    if (g_str_equal(k, "none"))
        return "wep";
    return k;
}
static const char *label_for(const Choice *list, guint n, const char *id) {
    for (guint i = 0; i < n; i++)
        if (g_strcmp0(list[i].id, id) == 0)
            return list[i].label;
    if (g_strcmp0(id, "wep") == 0)
        return "WEP";
    if (g_strcmp0(id, "ieee8021x") == 0)
        return "Dynamic WEP";
    return id;
}

static const Choice ip4_methods[] = {
    {NM_SETTING_IP4_CONFIG_METHOD_AUTO, "Automatic (DHCP)"},
    {NM_SETTING_IP4_CONFIG_METHOD_MANUAL, "Manual"},
    {NM_SETTING_IP4_CONFIG_METHOD_LINK_LOCAL, "Link-local only"},
    {NM_SETTING_IP4_CONFIG_METHOD_SHARED, "Shared with other computers"},
    {NM_SETTING_IP4_CONFIG_METHOD_DISABLED, "Off"},
};
static const Choice ip6_methods[] = {
    {NM_SETTING_IP6_CONFIG_METHOD_AUTO, "Automatic"},
    {NM_SETTING_IP6_CONFIG_METHOD_DHCP, "Automatic, DHCP only"},
    {NM_SETTING_IP6_CONFIG_METHOD_MANUAL, "Manual"},
    {NM_SETTING_IP6_CONFIG_METHOD_LINK_LOCAL, "Link-local only"},
    {NM_SETTING_IP6_CONFIG_METHOD_SHARED, "Shared with other computers"},
    {NM_SETTING_IP6_CONFIG_METHOD_DISABLED, "Off"},
};
static const char *ip_method(NMConnection *c, int family) {
    NMSettingIPConfig *s = family == AF_INET ? nm_connection_get_setting_ip4_config(c) : nm_connection_get_setting_ip6_config(c);
    const char *m = s ? nm_setting_ip_config_get_method(s) : NULL;
    return m ? m : NM_SETTING_IP4_CONFIG_METHOD_AUTO;
}

static const Choice cloned_choices[] = {
    {"", "Default"},
    {"permanent", "The adapter's own address"},
    {"stable", "Stable for this network"},
    {"random", "Random for each connection"},
    {"preserve", "Keep the current address"},
};
static const char *cloned_of(NMConnection *c) {
    NMSettingWireless *w = nm_connection_get_setting_wireless(c);
    NMSettingWired *e = nm_connection_get_setting_wired(c);
    if (w)
        return nm_setting_wireless_get_cloned_mac_address(w);
    if (e)
        return nm_setting_wired_get_cloned_mac_address(e);
    return NULL;
}

static const char *vpn_kind(const char *service) {
    static const Choice kinds[] = {{"openvpn", "OpenVPN"}, {"vpnc", "Cisco IPsec (vpnc)"},
                                   {"openconnect", "OpenConnect"}, {"strongswan", "IPsec (strongSwan)"},
                                   {"libreswan", "IPsec (Libreswan)"}, {"l2tp", "L2TP"}, {"pptp", "PPTP"},
                                   {"sstp", "SSTP"}, {"fortisslvpn", "Fortinet SSL VPN"}};
    const char *dot = service ? strrchr(service, '.') : NULL;
    return dot ? label_for(kinds, G_N_ELEMENTS(kinds), dot + 1) : "VPN";
}

static char *join_strings(const char *const *list, const char *separator) {
    GString *s = g_string_new(NULL);
    for (guint i = 0; list && list[i]; i++)
        g_string_append_printf(s, "%s%s", s->len ? separator : "", list[i]);
    return g_string_free(s, FALSE);
}

/* ---- Subpages ---- */

static NMConnection *editing_base; /* the connection a subpage shows, valid while it is built */

/* Identity */
static struct {
    GtkWidget *name, *ssid, *bssid, *hidden, *device, *cloned, *mtu;
} id_w;

static gboolean identity_fill(NMConnection *copy, GString *problem) {
    g_autofree char *name = trimmed(id_w.name);
    if (!*name) {
        g_string_assign(problem, "Give the connection a name.");
        return FALSE;
    }
    g_object_set(nm_connection_get_setting_connection(copy), NM_SETTING_CONNECTION_ID, name, NULL);
    if (!id_w.device)
        return TRUE;
    NMSettingWireless *w = nm_connection_get_setting_wireless(copy);
    NMSettingWired *e = nm_connection_get_setting_wired(copy);
    const char *device = chosen(id_w.device);
    device = device && *device ? device : NULL;
    const char *cloned = chosen(id_w.cloned);
    g_autofree char *typed = NULL;
    if (!cloned) {
        typed = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(id_w.cloned))))));
        if (*typed && !nm_utils_hwaddr_valid(typed, ETH_ALEN)) {
            g_string_printf(problem, "“%s” is not a MAC address such as 02:00:00:12:34:56.", typed);
            return FALSE;
        }
        cloned = typed;
    }
    cloned = cloned && *cloned ? cloned : NULL;
    guint mtu = (guint)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(id_w.mtu));
    if (w) {
        g_autofree char *ssid = g_strdup(text_of(id_w.ssid));
        if (!*ssid || strlen(ssid) > 32) {
            g_string_assign(problem, "The network name (SSID) must be 1 to 32 characters long.");
            return FALSE;
        }
        g_autoptr(GBytes) bytes = g_bytes_new(ssid, strlen(ssid));
        g_autofree char *bssid = trimmed(id_w.bssid);
        if (*bssid && !nm_utils_hwaddr_valid(bssid, ETH_ALEN)) {
            g_string_printf(problem, "“%s” is not an access point address (BSSID).", bssid);
            return FALSE;
        }
        g_object_set(w, NM_SETTING_WIRELESS_SSID, bytes, NM_SETTING_WIRELESS_BSSID, *bssid ? bssid : NULL,
                     NM_SETTING_WIRELESS_HIDDEN, gtk_switch_get_active(GTK_SWITCH(id_w.hidden)),
                     NM_SETTING_WIRELESS_MAC_ADDRESS, device, NM_SETTING_WIRELESS_CLONED_MAC_ADDRESS, cloned,
                     NM_SETTING_WIRELESS_MTU, mtu, NULL);
    } else if (e) {
        g_object_set(e, NM_SETTING_WIRED_MAC_ADDRESS, device, NM_SETTING_WIRED_CLONED_MAC_ADDRESS, cloned,
                     NM_SETTING_WIRED_MTU, mtu, NULL);
    }
    return TRUE;
}

static GtkWidget *device_choice(NMConnection *c, gboolean wireless, const char *current) {
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "", "Any adapter");
    gboolean found = !current;
    const GPtrArray *all = nm_client_get_devices(fg_nm);
    for (guint i = 0; all && i < all->len; i++) {
        NMDevice *d = g_ptr_array_index(all, i);
        if (wireless ? !NM_IS_DEVICE_WIFI(d) : !NM_IS_DEVICE_ETHERNET(d))
            continue;
        const char *mac = wireless ? nm_device_wifi_get_permanent_hw_address(NM_DEVICE_WIFI(d))
                                   : nm_device_ethernet_get_permanent_hw_address(NM_DEVICE_ETHERNET(d));
        if (!mac || !*mac)
            mac = nm_device_get_hw_address(d);
        if (!mac)
            continue;
        g_autofree char *label = g_strdup_printf("%s (%s)", nm_device_get_iface(d), mac);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), mac, label);
        found |= current && g_ascii_strcasecmp(mac, current) == 0;
        if (current && g_ascii_strcasecmp(mac, current) == 0)
            current = mac;
    }
    if (!found)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), current, current);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current ? current : "");
    (void)c;
    atk_object_set_name(gtk_widget_get_accessible(combo), "Adapter");
    return watch(combo);
}

static void identity_page(GtkWidget *body, NMConnection *c) {
    memset(&id_w, 0, sizeof id_w);
    NMSettingWireless *w = nm_connection_get_setting_wireless(c);
    NMSettingWired *e = nm_connection_get_setting_wired(c);
    GtkWidget *card = fg_group(body, "Connection");
    id_w.name = entry("Name", nm_connection_get_id(c), NULL);
    fg_row(card, "Name", NULL, id_w.name);
    if (w) {
        GBytes *ssid = nm_setting_wireless_get_ssid(w);
        g_autofree char *text = ssid ? nm_utils_ssid_to_utf8(g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid)) : NULL;
        id_w.ssid = entry("Network name (SSID)", text, NULL);
        fg_row(card, "Network name (SSID)", NULL, id_w.ssid);
        id_w.bssid = entry("Access point (BSSID)", nm_setting_wireless_get_bssid(w), "Any");
        fg_row(card, "Access point (BSSID)", "Join only this access point of the network.", id_w.bssid);
        id_w.hidden = toggle("Hidden network", nm_setting_wireless_get_hidden(w));
        fg_row(card, "Hidden network", "The network does not announce its name, so it is searched for by name.",
               id_w.hidden);
    }
    if (!w && !e)
        return;
    GtkWidget *hw = fg_group(body, "Hardware");
    id_w.device = device_choice(c, w != NULL, w ? nm_setting_wireless_get_mac_address(w) : nm_setting_wired_get_mac_address(e));
    fg_row(hw, "Adapter", "Use this connection only with one adapter.", id_w.device);
    id_w.cloned = gtk_combo_box_text_new_with_entry();
    const char *cloned = cloned_of(c);
    gboolean known = FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(cloned_choices); i++) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(id_w.cloned), cloned_choices[i].id, cloned_choices[i].label);
        known |= g_strcmp0(cloned_choices[i].id, cloned ? cloned : "") == 0;
    }
    if (known)
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(id_w.cloned), cloned ? cloned : "");
    else
        gtk_entry_set_text(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(id_w.cloned))), cloned);
    gtk_entry_set_width_chars(GTK_ENTRY(gtk_bin_get_child(GTK_BIN(id_w.cloned))), 24);
    atk_object_set_name(gtk_widget_get_accessible(id_w.cloned), "MAC address");
    watch(id_w.cloned);
    fg_row(hw, "MAC address", w ? "A random address keeps networks from recognizing this computer. Or type one."
                                : "The address this computer shows the network. Or type one.",
           id_w.cloned);
    id_w.mtu = number("MTU", (int)(w ? nm_setting_wireless_get_mtu(w) : nm_setting_wired_get_mtu(e)), 65535, "Automatic");
    fg_row(hw, "MTU", "The largest packet, in bytes.", id_w.mtu);
}

/* 802.1X, for Enterprise Wi-Fi and for wired networks */
static struct {
    GtkWidget *card, *method, *identity, *anonymous, *domain, *ca, *no_ca, *peap, *inner, *password, *cert, *key,
        *key_password;
    GtkWidget *r_anonymous, *r_domain, *r_ca, *r_no_ca, *r_peap, *r_inner, *r_password, *r_cert, *r_key, *r_key_password;
    char *inner_now;
} x;

static const Choice eap_methods[] = {
    {"peap", "Protected EAP (PEAP)"}, {"ttls", "Tunneled TLS (TTLS)"}, {"tls", "TLS (certificates)"}, {"pwd", "PWD"}};
static const Choice peap_inner[] = {{"mschapv2", "MSCHAPv2"}, {"gtc", "GTC"}, {"md5", "MD5"}};
/* TTLS inner methods: "eap:" ones are phase2-autheap, the others phase2-auth. */
static const Choice ttls_inner[] = {{"pap", "PAP"},
                                    {"mschap", "MSCHAP"},
                                    {"eap:mschapv2", "MSCHAPv2"},
                                    {"mschapv2", "MSCHAPv2 (no EAP)"},
                                    {"chap", "CHAP"},
                                    {"eap:md5", "MD5"},
                                    {"eap:gtc", "GTC"}};

static void eap_inner_list(void) {
    const char *method = chosen(x.method);
    const Choice *list = g_strcmp0(method, "ttls") == 0 ? ttls_inner : peap_inner;
    guint n = g_strcmp0(method, "ttls") == 0 ? G_N_ELEMENTS(ttls_inner) : G_N_ELEMENTS(peap_inner);
    g_autofree char *keep = g_strdup(chosen(x.inner) ? chosen(x.inner) : x.inner_now);
    g_signal_handlers_block_by_func(x.inner, touched_widget, NULL);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(x.inner));
    for (guint i = 0; i < n; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(x.inner), list[i].id, list[i].label);
    if (!keep || !gtk_combo_box_set_active_id(GTK_COMBO_BOX(x.inner), keep))
        gtk_combo_box_set_active(GTK_COMBO_BOX(x.inner), 0);
    g_signal_handlers_unblock_by_func(x.inner, touched_widget, NULL);
}
static void eap_shown(void) {
    const char *m = chosen(x.method);
    gboolean tls = g_strcmp0(m, "tls") == 0, pwd = g_strcmp0(m, "pwd") == 0, peap = g_strcmp0(m, "peap") == 0;
    gboolean tunnel = !tls && !pwd;
    vis_row(x.r_anonymous, tunnel);
    vis_row(x.r_domain, !pwd);
    vis_row(x.r_no_ca, !pwd);
    vis_row(x.r_ca, !pwd && !gtk_switch_get_active(GTK_SWITCH(x.no_ca)));
    vis_row(x.r_peap, peap);
    vis_row(x.r_inner, tunnel);
    vis_row(x.r_password, !tls);
    vis_row(x.r_cert, tls);
    vis_row(x.r_key, tls);
    vis_row(x.r_key_password, tls);
    if (tunnel)
        eap_inner_list();
}
static void eap_changed(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    eap_shown();
}
static void eap_no_ca(GObject *o, GParamSpec *p, gpointer data) {
    (void)o;
    (void)p;
    (void)data;
    eap_shown();
}

static char *cert_path(NMSetting8021x *s, int which) {
    NMSetting8021xCKScheme scheme = which == 0   ? nm_setting_802_1x_get_ca_cert_scheme(s)
                                    : which == 1 ? nm_setting_802_1x_get_client_cert_scheme(s)
                                                 : nm_setting_802_1x_get_private_key_scheme(s);
    if (scheme != NM_SETTING_802_1X_CK_SCHEME_PATH)
        return NULL;
    return g_strdup(which == 0 ? nm_setting_802_1x_get_ca_cert_path(s)
                    : which == 1 ? nm_setting_802_1x_get_client_cert_path(s)
                                 : nm_setting_802_1x_get_private_key_path(s));
}

static void eap_group(GtkWidget *body, NMConnection *c, const char *title) {
    g_free(x.inner_now);
    memset(&x, 0, sizeof x);
    NMSetting8021x *s = nm_connection_get_setting_802_1x(c);
    const char *method = s && nm_setting_802_1x_get_num_eap_methods(s) ? nm_setting_802_1x_get_eap_method(s, 0) : "peap";
    x.card = fg_group(body, title);
    x.method = choices("Authentication", eap_methods, G_N_ELEMENTS(eap_methods), method);
    fg_row(x.card, "Authentication", NULL, x.method);
    x.identity = entry("Username", s ? nm_setting_802_1x_get_identity(s) : NULL, NULL);
    fg_row(x.card, "Username", "Your identity on the network.", x.identity);
    x.password = secret_entry("Password", s ? nm_setting_802_1x_get_password(s) : NULL,
                              s && !secrets_read(editing_base) ? "Saved" : NULL);
    x.r_password = row(x.card, "Password", NULL, x.password);
    x.anonymous = entry("Anonymous identity", s ? nm_setting_802_1x_get_anonymous_identity(s) : NULL, "Optional");
    x.r_anonymous = row(x.card, "Anonymous identity", "Sent before the secure tunnel is set up.", x.anonymous);
    x.inner = gtk_combo_box_text_new();
    atk_object_set_name(gtk_widget_get_accessible(x.inner), "Inner authentication");
    watch(x.inner);
    const char *auth = s ? nm_setting_802_1x_get_phase2_auth(s) : NULL;
    const char *autheap = s ? nm_setting_802_1x_get_phase2_autheap(s) : NULL;
    x.inner_now = autheap ? g_strdup_printf("%s%s", g_strcmp0(method, "ttls") == 0 ? "eap:" : "", autheap) : g_strdup(auth);
    x.r_inner = row(x.card, "Inner authentication", NULL, x.inner);
    const char *version = s ? nm_setting_802_1x_get_phase1_peapver(s) : NULL;
    static const Choice versions[] = {{"", "Automatic"}, {"0", "Version 0"}, {"1", "Version 1"}};
    x.peap = choices("PEAP version", versions, G_N_ELEMENTS(versions), version ? version : "");
    x.r_peap = row(x.card, "PEAP version", NULL, x.peap);

    GtkWidget *trust = fg_group(body, "Server certificate");
    x.domain = entry("Domain", s ? nm_setting_802_1x_get_domain_suffix_match(s) : NULL, "Optional, such as example.com");
    x.r_domain = row(trust, "Domain", "The server's certificate must belong to this domain.", x.domain);
    g_autofree char *ca = s ? cert_path(s, 0) : NULL;
    gboolean none = s && !ca && !nm_setting_802_1x_get_system_ca_certs(s);
    x.no_ca = toggle("No CA certificate is required", none);
    g_signal_connect(x.no_ca, "notify::active", G_CALLBACK(eap_no_ca), NULL);
    x.r_no_ca = row(trust, "No CA certificate is required", "The server is not checked. Anyone who imitates it can read the password.", x.no_ca);
    x.ca = file_button("CA certificate", ca);
    x.r_ca = row(trust, "CA certificate", "Leave it empty to trust the system's certificates.", x.ca);

    GtkWidget *mine = fg_group(body, "Your certificate");
    g_autofree char *cert = s ? cert_path(s, 1) : NULL;
    g_autofree char *key = s ? cert_path(s, 2) : NULL;
    x.cert = file_button("User certificate", cert);
    x.r_cert = row(mine, "User certificate", NULL, x.cert);
    x.key = file_button("Private key", key);
    x.r_key = row(mine, "Private key", NULL, x.key);
    x.key_password = secret_entry("Private key password", s ? nm_setting_802_1x_get_private_key_password(s) : NULL, NULL);
    x.r_key_password = row(mine, "Private key password", NULL, x.key_password);
    g_signal_connect(x.method, "changed", G_CALLBACK(eap_changed), NULL);
}
/* After show_all: hide what the chosen method does not use. */
static void eap_settle(void) {
    if (!x.method)
        return;
    eap_shown();
    const char *m = chosen(x.method);
    vis_group(x.r_cert ? gtk_widget_get_parent(x.r_cert) : NULL, g_strcmp0(m, "tls") == 0);
    vis_group(x.r_domain ? gtk_widget_get_parent(x.r_domain) : NULL, g_strcmp0(m, "pwd") != 0);
}
static void eap_method_settle(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    eap_settle();
}
static void eap_visible(gboolean on) {
    vis_group(x.card, on);
    if (!on) {
        vis_group(gtk_widget_get_parent(x.r_cert), FALSE);
        vis_group(gtk_widget_get_parent(x.r_domain), FALSE);
    } else {
        eap_settle();
    }
}

static gboolean eap_fill(NMConnection *copy, GString *problem) {
    const char *m = chosen(x.method);
    NMSetting8021x *old = nm_connection_get_setting_802_1x(copy);
    g_autofree char *kept_password = old && nm_setting_802_1x_get_password(old) ? g_strdup(nm_setting_802_1x_get_password(old)) : NULL;
    NMSetting8021x *s = NM_SETTING_802_1X(nm_setting_802_1x_new());
    nm_connection_add_setting(copy, NM_SETTING(s)); /* replaces the old one */
    nm_setting_802_1x_add_eap_method(s, m);
    g_autofree char *identity = trimmed(x.identity);
    if (!*identity) {
        g_string_assign(problem, "Enter your username.");
        return FALSE;
    }
    g_object_set(s, NM_SETTING_802_1X_IDENTITY, identity, NULL);
    gboolean tls = g_str_equal(m, "tls"), pwd = g_str_equal(m, "pwd");
    GError *error = NULL;
    if (!tls) {
        const char *password = text_of(x.password);
        if (*password)
            g_object_set(s, NM_SETTING_802_1X_PASSWORD, password, NULL);
        else if (kept_password)
            g_object_set(s, NM_SETTING_802_1X_PASSWORD, kept_password, NULL);
    }
    if (!pwd) {
        g_autofree char *domain = trimmed(x.domain);
        if (*domain)
            g_object_set(s, NM_SETTING_802_1X_DOMAIN_SUFFIX_MATCH, domain, NULL);
        g_autofree char *ca = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(x.ca));
        if (gtk_switch_get_active(GTK_SWITCH(x.no_ca))) {
            g_object_set(s, NM_SETTING_802_1X_SYSTEM_CA_CERTS, FALSE, NULL);
        } else if (ca) {
            if (!nm_setting_802_1x_set_ca_cert(s, ca, NM_SETTING_802_1X_CK_SCHEME_PATH, NULL, &error)) {
                g_string_printf(problem, "The CA certificate cannot be used: %s", error->message);
                g_error_free(error);
                return FALSE;
            }
        } else {
            g_object_set(s, NM_SETTING_802_1X_SYSTEM_CA_CERTS, TRUE, NULL);
        }
    }
    if (!tls && !pwd) {
        g_autofree char *anonymous = trimmed(x.anonymous);
        if (*anonymous)
            g_object_set(s, NM_SETTING_802_1X_ANONYMOUS_IDENTITY, anonymous, NULL);
        const char *inner = chosen(x.inner);
        if (inner && g_str_has_prefix(inner, "eap:"))
            g_object_set(s, NM_SETTING_802_1X_PHASE2_AUTHEAP, inner + 4, NULL);
        else if (inner)
            g_object_set(s, NM_SETTING_802_1X_PHASE2_AUTH, inner, NULL);
        const char *version = chosen(x.peap);
        if (g_str_equal(m, "peap") && version && *version)
            g_object_set(s, NM_SETTING_802_1X_PHASE1_PEAPVER, version, NULL);
    }
    if (tls) {
        g_autofree char *cert = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(x.cert));
        g_autofree char *key = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(x.key));
        if (!cert || !key) {
            g_string_assign(problem, "Choose your certificate and its private key.");
            return FALSE;
        }
        if (!nm_setting_802_1x_set_client_cert(s, cert, NM_SETTING_802_1X_CK_SCHEME_PATH, NULL, &error) ||
            !nm_setting_802_1x_set_private_key(s, key, text_of(x.key_password), NM_SETTING_802_1X_CK_SCHEME_PATH, NULL,
                                               &error)) {
            g_string_printf(problem, "The certificate or key cannot be used: %s", error->message);
            g_error_free(error);
            return FALSE;
        }
    }
    return TRUE;
}

/* Security */
static struct {
    GtkWidget *mode, *psk, *r_psk, *wep, *r_wep, *wired_on;
    char *original;
} sec;

static void security_shown(void) {
    if (sec.wired_on) {
        eap_visible(gtk_switch_get_active(GTK_SWITCH(sec.wired_on)));
        return;
    }
    const char *m = chosen(sec.mode);
    vis_row(sec.r_psk, g_strcmp0(m, "wpa-psk") == 0 || g_strcmp0(m, "sae") == 0);
    vis_row(sec.r_wep, g_strcmp0(m, "wep") == 0);
    eap_visible(g_str_has_prefix(m, "wpa-eap"));
}
static void security_changed(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    security_shown();
}
static void security_switched(GObject *o, GParamSpec *p, gpointer data) {
    (void)o;
    (void)p;
    (void)data;
    security_shown();
}

static gboolean security_fill(NMConnection *copy, GString *problem) {
    if (sec.wired_on) {
        if (!gtk_switch_get_active(GTK_SWITCH(sec.wired_on))) {
            nm_connection_remove_setting(copy, NM_TYPE_SETTING_802_1X);
            return TRUE;
        }
        return eap_fill(copy, problem);
    }
    const char *m = chosen(sec.mode);
    if (g_str_equal(m, "none")) {
        nm_connection_remove_setting(copy, NM_TYPE_SETTING_WIRELESS_SECURITY);
        nm_connection_remove_setting(copy, NM_TYPE_SETTING_802_1X);
        return TRUE;
    }
    NMSettingWirelessSecurity *s = nm_connection_get_setting_wireless_security(copy);
    gboolean same = g_strcmp0(m, sec.original) == 0;
    g_autofree char *kept_psk = s && nm_setting_wireless_security_get_psk(s) ? g_strdup(nm_setting_wireless_security_get_psk(s)) : NULL;
    if (!s || !same) {
        s = NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
        nm_connection_add_setting(copy, NM_SETTING(s));
    }
    if (!g_str_has_prefix(m, "wpa-eap"))
        nm_connection_remove_setting(copy, NM_TYPE_SETTING_802_1X);
    if (g_str_equal(m, "wep")) {
        g_autofree char *key = trimmed(sec.wep);
        if (!*key && !same) {
            g_string_assign(problem, "Enter the network's WEP key.");
            return FALSE;
        }
        g_object_set(s, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "none", NULL);
        if (*key)
            nm_setting_wireless_security_set_wep_key(s, 0, key);
        return TRUE;
    }
    g_object_set(s, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, m, NULL);
    if (g_str_equal(m, "wpa-psk") || g_str_equal(m, "sae")) {
        const char *psk = text_of(sec.psk);
        if (!*psk && !(same && kept_psk) && !(same && !secrets_read(editing_base))) {
            g_string_assign(problem, "Enter the network's password.");
            return FALSE;
        }
        if (*psk && g_str_equal(m, "wpa-psk") && !nm_utils_wpa_psk_valid(psk)) {
            g_string_assign(problem, "A WPA password has 8 to 63 characters.");
            return FALSE;
        }
        g_object_set(s, NM_SETTING_WIRELESS_SECURITY_PSK, *psk ? psk : kept_psk, NULL);
        return TRUE;
    }
    if (g_str_has_prefix(m, "wpa-eap"))
        return eap_fill(copy, problem);
    return TRUE;
}

static void security_page(GtkWidget *body, NMConnection *c) {
    g_free(sec.original);
    memset(&sec, 0, sizeof sec);
    if (nm_connection_get_setting_wireless(c)) {
        GtkWidget *card = fg_group(body, "Security");
        sec.original = g_strdup(wifi_mode(c));
        sec.mode = choices("Security", wifi_security, G_N_ELEMENTS(wifi_security), sec.original);
        if (g_str_equal(sec.original, "wep")) /* offered only to networks that still use it */
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(sec.mode), "wep", "WEP (insecure)");
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(sec.mode), sec.original);
        fg_row(card, "Security", NULL, sec.mode);
        NMSettingWirelessSecurity *s = nm_connection_get_setting_wireless_security(c);
        gboolean saved = s && !secrets_read(editing_base);
        sec.psk = secret_entry("Password", s ? nm_setting_wireless_security_get_psk(s) : NULL, saved ? "Saved" : NULL);
        sec.r_psk = row(card, "Password", NULL, sec.psk);
        sec.wep = secret_entry("WEP key", s ? nm_setting_wireless_security_get_wep_key(s, 0) : NULL, NULL);
        sec.r_wep = row(card, "WEP key", NULL, sec.wep);
        g_signal_connect(sec.mode, "changed", G_CALLBACK(security_changed), NULL);
        eap_group(body, c, "Enterprise sign-in");
    } else {
        GtkWidget *card = fg_group(body, "Security");
        sec.wired_on = toggle("802.1X security", nm_connection_get_setting_802_1x(c) != NULL);
        fg_row(card, "802.1X security", "Sign in to the network before it lets this computer on.", sec.wired_on);
        g_signal_connect(sec.wired_on, "notify::active", G_CALLBACK(security_switched), NULL);
        eap_group(body, c, "Sign-in");
    }
    g_signal_connect_after(x.method, "changed", G_CALLBACK(eap_method_settle), NULL);
}

/* IPv4 and IPv6 */
static struct {
    int family;
    GtkWidget *method, *addresses, *address_card, *gateway, *r_gateway, *dns_auto, *dns, *search, *routes_auto, *routes,
        *never_default, *privacy, *dns_card, *route_card, *add_address, *add_route;
} ipw;

static void remove_line(GtkButton *button, gpointer data) {
    (void)data;
    GtkWidget *line = g_object_get_data(G_OBJECT(button), "line");
    gtk_widget_destroy(line);
    touched();
}
static GtkWidget *line_box(GtkWidget *list, const char *remove_name) {
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(remove), GTK_RELIEF_NONE);
    atk_object_set_name(gtk_widget_get_accessible(remove), remove_name);
    gtk_widget_set_tooltip_text(remove, remove_name);
    g_object_set_data(G_OBJECT(remove), "line", line);
    g_signal_connect(remove, "clicked", G_CALLBACK(remove_line), NULL);
    gtk_box_pack_end(GTK_BOX(line), remove, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(list), line, FALSE, FALSE, 0);
    return line;
}
static GtkWidget *wide_entry(const char *name, const char *text, const char *placeholder, int chars) {
    GtkWidget *e = entry(name, text, placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(e), chars);
    return e;
}
static void address_line(const char *text) {
    GtkWidget *line = line_box(ipw.addresses, "Remove address");
    GtkWidget *e = wide_entry("Address", text, ipw.family == AF_INET ? "192.168.1.20/24" : "2001:db8::20/64", 30);
    g_object_set_data(G_OBJECT(line), "address", e);
    gtk_box_pack_start(GTK_BOX(line), e, TRUE, TRUE, 0);
    gtk_widget_show_all(line);
}
static void route_line(const char *dest, const char *gateway, const char *metric) {
    GtkWidget *line = line_box(ipw.routes, "Remove route");
    GtkWidget *d = wide_entry("Destination", dest, ipw.family == AF_INET ? "10.0.0.0/8" : "2001:db8::/32", 18);
    GtkWidget *g = wide_entry("Route gateway", gateway, "Gateway, optional", 14);
    GtkWidget *m = wide_entry("Metric", metric, "Metric", 6);
    g_object_set_data(G_OBJECT(line), "destination", d);
    g_object_set_data(G_OBJECT(line), "gateway", g);
    g_object_set_data(G_OBJECT(line), "metric", m);
    gtk_box_pack_start(GTK_BOX(line), d, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(line), g, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(line), m, FALSE, FALSE, 0);
    gtk_widget_show_all(line);
}
static void add_address(GtkButton *b, gpointer data) {
    (void)b;
    (void)data;
    address_line(NULL);
    touched();
}
static void add_route(GtkButton *b, gpointer data) {
    (void)b;
    (void)data;
    route_line(NULL, NULL, NULL);
    touched();
}

static void ip_shown(void) {
    const char *m = chosen(ipw.method);
    gboolean manual = g_strcmp0(m, "manual") == 0, shared = g_strcmp0(m, "shared") == 0;
    gboolean configured = g_strcmp0(m, "auto") == 0 || g_strcmp0(m, "dhcp") == 0 || manual;
    vis_group(ipw.address_card, manual || shared);
    vis_row(ipw.r_gateway, manual);
    vis_group(ipw.dns_card, configured);
    vis_group(ipw.route_card, configured);
    gtk_widget_set_sensitive(ipw.dns_auto, !manual);
    gtk_widget_set_sensitive(ipw.routes_auto, !manual);
}
static void ip_changed(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    ip_shown();
}

static GtkWidget *list_card(GtkWidget *body, const char *title, GtkWidget **list, const char *add_label,
                            GCallback add) {
    GtkWidget *card = fg_group(body, title);
    *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(card), *list, FALSE, FALSE, 0);
    GtkWidget *button = gtk_button_new_with_label(add_label);
    gtk_widget_set_halign(button, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-subtle");
    gtk_widget_set_margin_start(button, 8);
    gtk_widget_set_margin_top(button, 4);
    gtk_widget_set_margin_bottom(button, 6);
    g_signal_connect(button, "clicked", add, NULL);
    gtk_box_pack_start(GTK_BOX(card), button, FALSE, FALSE, 0);
    return card;
}

static gboolean parse_address(int family, const char *text, char **address, guint *prefix) {
    g_autofree char *copy = g_strstrip(g_strdup(text));
    char *slash = strchr(copy, '/');
    guint p = family == AF_INET ? 24 : 64;
    if (slash) {
        *slash = '\0';
        const char *size = slash + 1;
        if (family == AF_INET && strchr(size, '.')) {
            struct in_addr mask;
            if (inet_pton(AF_INET, size, &mask) != 1)
                return FALSE;
            p = nm_utils_ip4_netmask_to_prefix(mask.s_addr);
        } else {
            char *end = NULL;
            long n = strtol(size, &end, 10);
            if (!*size || *end || n < 0 || n > (family == AF_INET ? 32 : 128))
                return FALSE;
            p = (guint)n;
        }
    }
    if (!nm_utils_ipaddr_valid(family, copy))
        return FALSE;
    *address = g_strdup(copy);
    *prefix = p;
    return TRUE;
}

static gboolean ip_fill(NMConnection *copy, GString *problem) {
    int family = ipw.family;
    const char *example = family == AF_INET ? "192.168.1.20/24" : "2001:db8::20/64";
    NMSettingIPConfig *s = family == AF_INET ? nm_connection_get_setting_ip4_config(copy) : nm_connection_get_setting_ip6_config(copy);
    if (!s) {
        s = NM_SETTING_IP_CONFIG(family == AF_INET ? nm_setting_ip4_config_new() : nm_setting_ip6_config_new());
        nm_connection_add_setting(copy, NM_SETTING(s));
    }
    const char *method = chosen(ipw.method);
    g_object_set(s, NM_SETTING_IP_CONFIG_METHOD, method, NULL);
    nm_setting_ip_config_clear_addresses(s);
    g_object_set(s, NM_SETTING_IP_CONFIG_GATEWAY, NULL, NULL);
    gboolean manual = g_str_equal(method, "manual"), shared = g_str_equal(method, "shared");
    if (manual || shared) {
        GList *lines = gtk_container_get_children(GTK_CONTAINER(ipw.addresses));
        for (GList *l = lines; l; l = l->next) {
            GtkWidget *e = g_object_get_data(l->data, "address");
            g_autofree char *typed = e ? trimmed(e) : NULL;
            if (!typed || !*typed)
                continue;
            g_autofree char *address = NULL;
            guint prefix = 0;
            if (!parse_address(family, text_of(e), &address, &prefix)) {
                g_string_printf(problem, "“%s” is not an address such as %s.", text_of(e), example);
                g_list_free(lines);
                return FALSE;
            }
            NMIPAddress *a = nm_ip_address_new(family, address, prefix, NULL);
            nm_setting_ip_config_add_address(s, a);
            nm_ip_address_unref(a);
        }
        g_list_free(lines);
        if (manual && !nm_setting_ip_config_get_num_addresses(s)) {
            g_string_printf(problem, "Add at least one address, such as %s.", example);
            return FALSE;
        }
        g_autofree char *gateway = trimmed(ipw.gateway);
        if (manual && *gateway) {
            if (!nm_utils_ipaddr_valid(family, gateway)) {
                g_string_printf(problem, "The gateway “%s” is not an address.", gateway);
                return FALSE;
            }
            if (!gtk_switch_get_active(GTK_SWITCH(ipw.never_default)))
                g_object_set(s, NM_SETTING_IP_CONFIG_GATEWAY, gateway, NULL);
        }
    }
    nm_setting_ip_config_clear_dns(s);
    g_auto(GStrv) servers = g_strsplit_set(text_of(ipw.dns), ", ", -1);
    for (char **d = servers; *d; ++d) {
        if (!**d)
            continue;
        if (!nm_utils_ipaddr_valid(family, *d)) {
            g_string_printf(problem, "The DNS server “%s” is not an IPv%d address.", *d, family == AF_INET ? 4 : 6);
            return FALSE;
        }
        nm_setting_ip_config_add_dns(s, *d);
    }
    nm_setting_ip_config_clear_dns_searches(s);
    g_auto(GStrv) domains = g_strsplit_set(text_of(ipw.search), ", ", -1);
    for (char **d = domains; *d; ++d)
        if (**d)
            nm_setting_ip_config_add_dns_search(s, *d);
    nm_setting_ip_config_clear_routes(s);
    GList *lines = gtk_container_get_children(GTK_CONTAINER(ipw.routes));
    for (GList *l = lines; l; l = l->next) {
        GtkWidget *d = g_object_get_data(l->data, "destination");
        GtkWidget *g = g_object_get_data(l->data, "gateway");
        GtkWidget *m = g_object_get_data(l->data, "metric");
        g_autofree char *dest_text = d ? trimmed(d) : g_strdup("");
        if (!*dest_text)
            continue;
        g_autofree char *dest = NULL;
        guint prefix = 0;
        g_autofree char *gw = trimmed(g);
        g_autofree char *metric_text = trimmed(m);
        char *end = NULL;
        gint64 metric = *metric_text ? g_ascii_strtoll(metric_text, &end, 10) : -1;
        if (!parse_address(family, dest_text, &dest, &prefix) || (*gw && !nm_utils_ipaddr_valid(family, gw)) ||
            (*metric_text && (*end || metric < 0 || metric > G_MAXUINT32))) {
            g_string_printf(problem, "The route to “%s” needs a network such as %s, an optional gateway and a whole-number metric.",
                            dest_text, family == AF_INET ? "10.0.0.0/8" : "2001:db8::/32");
            g_list_free(lines);
            return FALSE;
        }
        GError *error = NULL;
        NMIPRoute *r = nm_ip_route_new(family, dest, prefix, *gw ? gw : NULL, metric, &error);
        if (!r) {
            g_string_assign(problem, error->message);
            g_error_free(error);
            g_list_free(lines);
            return FALSE;
        }
        nm_setting_ip_config_add_route(s, r);
        nm_ip_route_unref(r);
    }
    g_list_free(lines);
    g_object_set(s, NM_SETTING_IP_CONFIG_IGNORE_AUTO_DNS, !gtk_switch_get_active(GTK_SWITCH(ipw.dns_auto)),
                 NM_SETTING_IP_CONFIG_IGNORE_AUTO_ROUTES, !gtk_switch_get_active(GTK_SWITCH(ipw.routes_auto)),
                 NM_SETTING_IP_CONFIG_NEVER_DEFAULT, gtk_switch_get_active(GTK_SWITCH(ipw.never_default)), NULL);
    if (ipw.privacy)
        g_object_set(s, NM_SETTING_IP6_CONFIG_IP6_PRIVACY, atoi(chosen(ipw.privacy)), NULL);
    return TRUE;
}

static void ip_page(GtkWidget *body, NMConnection *c, int family) {
    memset(&ipw, 0, sizeof ipw);
    ipw.family = family;
    NMSettingIPConfig *s = family == AF_INET ? nm_connection_get_setting_ip4_config(c) : nm_connection_get_setting_ip6_config(c);
    GtkWidget *card = fg_group(body, family == AF_INET ? "IPv4" : "IPv6");
    const Choice *methods = family == AF_INET ? ip4_methods : ip6_methods;
    guint n = family == AF_INET ? G_N_ELEMENTS(ip4_methods) : G_N_ELEMENTS(ip6_methods);
    ipw.method = choices("Configure", methods, n, ip_method(c, family));
    fg_row(card, "Configure", NULL, ipw.method);
    if (family == AF_INET6) {
        static const Choice privacy[] = {{"-1", "Default"},
                                         {"0", "Off"},
                                         {"1", "On, prefer the permanent address"},
                                         {"2", "On, prefer temporary addresses"}};
        NMSettingIP6ConfigPrivacy now = s ? nm_setting_ip6_config_get_ip6_privacy(NM_SETTING_IP6_CONFIG(s))
                                          : NM_SETTING_IP6_CONFIG_PRIVACY_UNKNOWN;
        g_autofree char *id = g_strdup_printf("%d", (int)now);
        ipw.privacy = choices("Privacy extensions", privacy, G_N_ELEMENTS(privacy), id);
        fg_row(card, "Privacy extensions", "Temporary addresses make this computer harder to follow across sites.",
               ipw.privacy);
    }
    ipw.never_default = toggle("Use only for its own network",
                               s && nm_setting_ip_config_get_never_default(s));
    fg_row(card, "Use only for its own network",
           "Traffic to other places goes through another connection. Common for VPNs.", ipw.never_default);

    ipw.address_card = list_card(body, "Addresses", &ipw.addresses, "Add Address…", G_CALLBACK(add_address));
    for (guint i = 0; s && i < nm_setting_ip_config_get_num_addresses(s); i++) {
        NMIPAddress *a = nm_setting_ip_config_get_address(s, i);
        g_autofree char *text = g_strdup_printf("%s/%u", nm_ip_address_get_address(a), nm_ip_address_get_prefix(a));
        address_line(text);
    }
    if (!s || !nm_setting_ip_config_get_num_addresses(s))
        address_line(NULL);
    GtkWidget *gateway_card = ipw.address_card;
    ipw.gateway = entry("Gateway", s ? nm_setting_ip_config_get_gateway(s) : NULL,
                        family == AF_INET ? "192.168.1.1" : "2001:db8::1");
    ipw.r_gateway = row(gateway_card, "Gateway", "The router that leads to the internet.", ipw.gateway);

    ipw.dns_card = fg_group(body, "DNS");
    ipw.dns_auto = toggle("Automatic DNS", !s || !nm_setting_ip_config_get_ignore_auto_dns(s));
    fg_row(ipw.dns_card, "Automatic", "Use the DNS servers the network names, as well as those below.", ipw.dns_auto);
    GString *dns = g_string_new(NULL);
    for (guint i = 0; s && i < nm_setting_ip_config_get_num_dns(s); ++i)
        g_string_append_printf(dns, "%s%s", dns->len ? ", " : "", nm_setting_ip_config_get_dns(s, i));
    ipw.dns = entry("DNS servers", dns->str, family == AF_INET ? "1.1.1.1, 9.9.9.9" : "2606:4700:4700::1111");
    g_string_free(dns, TRUE);
    fg_row(ipw.dns_card, "Servers", "Separate them with commas.", ipw.dns);
    GString *search = g_string_new(NULL);
    for (guint i = 0; s && i < nm_setting_ip_config_get_num_dns_searches(s); ++i)
        g_string_append_printf(search, "%s%s", search->len ? ", " : "", nm_setting_ip_config_get_dns_search(s, i));
    ipw.search = entry("Search domains", search->str, "example.com");
    g_string_free(search, TRUE);
    fg_row(ipw.dns_card, "Search domains", "Short names such as “printer” are looked up in these domains.", ipw.search);

    ipw.route_card = list_card(body, "Routes", &ipw.routes, "Add Route…", G_CALLBACK(add_route));
    ipw.routes_auto = toggle("Automatic routes", !s || !nm_setting_ip_config_get_ignore_auto_routes(s));
    GtkWidget *auto_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(auto_row), "fg-row");
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    GtkWidget *t = gtk_label_new("Automatic");
    gtk_label_set_xalign(GTK_LABEL(t), 0);
    GtkWidget *dt = gtk_label_new("Use the routes the network names, as well as those below.");
    gtk_label_set_xalign(GTK_LABEL(dt), 0);
    gtk_label_set_line_wrap(GTK_LABEL(dt), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(dt), "fg-detail");
    gtk_box_pack_start(GTK_BOX(labels), t, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(labels), dt, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(auto_row), labels, TRUE, TRUE, 0);
    gtk_widget_set_valign(ipw.routes_auto, GTK_ALIGN_CENTER);
    gtk_box_pack_end(GTK_BOX(auto_row), ipw.routes_auto, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ipw.route_card), auto_row, FALSE, FALSE, 0);
    gtk_box_reorder_child(GTK_BOX(ipw.route_card), auto_row, 0);
    for (guint i = 0; s && i < nm_setting_ip_config_get_num_routes(s); i++) {
        NMIPRoute *r = nm_setting_ip_config_get_route(s, i);
        g_autofree char *dest = g_strdup_printf("%s/%u", nm_ip_route_get_dest(r), nm_ip_route_get_prefix(r));
        g_autofree char *metric = nm_ip_route_get_metric(r) >= 0 ? g_strdup_printf("%" G_GINT64_FORMAT, nm_ip_route_get_metric(r)) : NULL;
        route_line(dest, nm_ip_route_get_next_hop(r), metric);
    }
    g_signal_connect(ipw.method, "changed", G_CALLBACK(ip_changed), NULL);
}

/* VPN: the VPN type's own editor, as GNOME and nm-connection-editor show it, or WireGuard's peers. */
static GSList *vpn_plugins;
static NMVpnEditor *vpn_editor;
static NMConnection *vpn_editing;
static struct {
    GtkWidget *name, *private_key, *port, *peers;
} vw;

static void editor_changed(NMVpnEditor *editor, gpointer data) {
    (void)editor;
    (void)data;
    touched();
}

static gboolean wireguard_fill(NMConnection *copy, GString *problem) {
    NMSettingWireGuard *s = NM_SETTING_WIREGUARD(nm_connection_get_setting(copy, NM_TYPE_SETTING_WIREGUARD));
    if (!s)
        return TRUE;
    g_autofree char *key = trimmed(vw.private_key);
    if (*key) {
        if (!nm_utils_base64secret_decode(key, 32, NULL)) {
            g_string_assign(problem, "The private key must be a WireGuard key (44 characters of base64).");
            return FALSE;
        }
        g_object_set(s, NM_SETTING_WIREGUARD_PRIVATE_KEY, key, NULL);
    }
    g_object_set(s, NM_SETTING_WIREGUARD_LISTEN_PORT, (guint)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(vw.port)), NULL);
    nm_setting_wireguard_clear_peers(s);
    GList *cards = gtk_container_get_children(GTK_CONTAINER(vw.peers));
    for (GList *l = cards; l; l = l->next) {
        GtkWidget *pub = g_object_get_data(l->data, "public"), *endpoint = g_object_get_data(l->data, "endpoint");
        GtkWidget *allowed = g_object_get_data(l->data, "allowed"), *keepalive = g_object_get_data(l->data, "keepalive");
        GtkWidget *psk = g_object_get_data(l->data, "psk");
        if (!pub)
            continue;
        g_autofree char *public_key = trimmed(pub);
        NMWireGuardPeer *peer = nm_wireguard_peer_new();
        if (!nm_wireguard_peer_set_public_key(peer, public_key, TRUE)) {
            g_string_printf(problem, "“%s” is not a WireGuard public key.", public_key);
            nm_wireguard_peer_unref(peer);
            g_list_free(cards);
            return FALSE;
        }
        g_autofree char *ep = trimmed(endpoint);
        if (*ep && !nm_wireguard_peer_set_endpoint(peer, ep, TRUE)) {
            g_string_printf(problem, "“%s” is not an endpoint such as vpn.example.com:51820.", ep);
            nm_wireguard_peer_unref(peer);
            g_list_free(cards);
            return FALSE;
        }
        g_auto(GStrv) ips = g_strsplit_set(text_of(allowed), ", ", -1);
        for (char **ip = ips; *ip; ip++) {
            if (!**ip)
                continue;
            if (!nm_wireguard_peer_append_allowed_ip(peer, *ip, FALSE)) {
                g_string_printf(problem, "“%s” is not a network such as 0.0.0.0/0 or 10.0.0.0/24.", *ip);
                nm_wireguard_peer_unref(peer);
                g_list_free(cards);
                return FALSE;
            }
        }
        nm_wireguard_peer_set_persistent_keepalive(peer, (guint16)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(keepalive)));
        g_autofree char *shared = trimmed(psk);
        if (*shared) {
            nm_wireguard_peer_set_preshared_key(peer, shared, TRUE);
            nm_wireguard_peer_set_preshared_key_flags(peer, NM_SETTING_SECRET_FLAG_NONE);
        }
        GError *error = NULL;
        if (!nm_wireguard_peer_is_valid(peer, TRUE, TRUE, &error)) {
            g_string_assign(problem, error->message);
            g_error_free(error);
            nm_wireguard_peer_unref(peer);
            g_list_free(cards);
            return FALSE;
        }
        nm_wireguard_peer_seal(peer);
        nm_setting_wireguard_append_peer(s, peer);
        nm_wireguard_peer_unref(peer);
    }
    g_list_free(cards);
    return TRUE;
}

static gboolean vpn_fill(NMConnection *copy, GString *problem) {
    g_autofree char *name = trimmed(vw.name);
    if (!*name) {
        g_string_assign(problem, "Give the VPN a name.");
        return FALSE;
    }
    g_object_set(nm_connection_get_setting_connection(copy), NM_SETTING_CONNECTION_ID, name, NULL);
    if (nm_connection_is_type(copy, NM_SETTING_WIREGUARD_SETTING_NAME))
        return wireguard_fill(copy, problem);
    if (vpn_editor) {
        GError *error = NULL;
        if (!nm_vpn_editor_update_connection(vpn_editor, copy, &error)) {
            g_string_printf(problem, "The VPN settings are not complete%s%s", error ? ": " : ".", error ? error->message : "");
            g_clear_error(&error);
            return FALSE;
        }
    }
    return TRUE;
}

static void remove_peer(GtkButton *b, gpointer data) {
    (void)data;
    gtk_widget_destroy(g_object_get_data(G_OBJECT(b), "section"));
    touched();
}
static void peer_card(NMWireGuardPeer *peer, guint index) {
    g_autofree char *title = g_strdup_printf("Peer %u", index);
    GtkWidget *card = fg_group(vw.peers, title);
    GtkWidget *section = gtk_widget_get_parent(card);
    GtkWidget *pub = entry("Public key", peer ? nm_wireguard_peer_get_public_key(peer) : NULL, NULL);
    gtk_entry_set_width_chars(GTK_ENTRY(pub), 30);
    fg_row(card, "Public key", NULL, pub);
    GtkWidget *endpoint = entry("Endpoint", peer ? nm_wireguard_peer_get_endpoint(peer) : NULL, "vpn.example.com:51820");
    fg_row(card, "Endpoint", NULL, endpoint);
    GString *ips = g_string_new(NULL);
    for (guint i = 0; peer && i < nm_wireguard_peer_get_allowed_ips_len(peer); i++)
        g_string_append_printf(ips, "%s%s", ips->len ? ", " : "", nm_wireguard_peer_get_allowed_ip(peer, i, NULL));
    GtkWidget *allowed = entry("Allowed IPs", ips->str, "0.0.0.0/0, ::/0");
    g_string_free(ips, TRUE);
    fg_row(card, "Allowed IPs", "The networks reached through this peer.", allowed);
    GtkWidget *keepalive = number("Keep alive", peer ? nm_wireguard_peer_get_persistent_keepalive(peer) : 0, 65535, "Off");
    fg_row(card, "Keep alive", "Seconds between messages that keep the tunnel open behind a router.", keepalive);
    GtkWidget *psk = secret_entry("Preshared key", peer ? nm_wireguard_peer_get_preshared_key(peer) : NULL, "Optional");
    fg_row(card, "Preshared key", NULL, psk);
    GtkWidget *remove = gtk_button_new_with_label("Remove Peer");
    g_object_set_data(G_OBJECT(remove), "section", section);
    g_signal_connect(remove, "clicked", G_CALLBACK(remove_peer), NULL);
    fg_row(card, "Remove this peer", NULL, remove);
    g_object_set_data(G_OBJECT(section), "public", pub);
    g_object_set_data(G_OBJECT(section), "endpoint", endpoint);
    g_object_set_data(G_OBJECT(section), "allowed", allowed);
    g_object_set_data(G_OBJECT(section), "keepalive", keepalive);
    g_object_set_data(G_OBJECT(section), "psk", psk);
}
static void add_peer(GtkButton *b, gpointer data) {
    (void)b;
    (void)data;
    GList *cards = gtk_container_get_children(GTK_CONTAINER(vw.peers));
    peer_card(NULL, g_list_length(cards) + 1);
    g_list_free(cards);
    gtk_widget_show_all(vw.peers);
    touched();
}

static void vpn_page(GtkWidget *body, NMConnection *c) {
    memset(&vw, 0, sizeof vw);
    g_clear_object(&vpn_editor);
    g_clear_object(&vpn_editing);
    GtkWidget *card = fg_group(body, "VPN");
    vw.name = entry("Name", nm_connection_get_id(c), NULL);
    fg_row(card, "Name", NULL, vw.name);
    NMSettingWireGuard *wg = NM_SETTING_WIREGUARD(nm_connection_get_setting(c, NM_TYPE_SETTING_WIREGUARD));
    if (wg) {
        vw.private_key = secret_entry("Private key", nm_setting_wireguard_get_private_key(wg),
                                      secrets_read(editing_base) ? NULL : "Saved");
        fg_row(card, "Private key", NULL, vw.private_key);
        vw.port = number("Listen port", (int)nm_setting_wireguard_get_listen_port(wg), 65535, "Automatic");
        fg_row(card, "Listen port", NULL, vw.port);
        vw.peers = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
        gtk_box_pack_start(GTK_BOX(body), vw.peers, FALSE, FALSE, 0);
        for (guint i = 0; i < nm_setting_wireguard_get_peers_len(wg); i++)
            peer_card(nm_setting_wireguard_get_peer(wg, i), i + 1);
        GtkWidget *add = gtk_button_new_with_label("Add Peer…");
        gtk_widget_set_halign(add, GTK_ALIGN_START);
        g_signal_connect(add, "clicked", G_CALLBACK(add_peer), NULL);
        gtk_box_pack_start(GTK_BOX(body), add, FALSE, FALSE, 0);
        return;
    }
    NMSettingVpn *v = nm_connection_get_setting_vpn(c);
    const char *service = v ? nm_setting_vpn_get_service_type(v) : NULL;
    if (!vpn_plugins)
        vpn_plugins = nm_vpn_plugin_info_list_load();
    NMVpnPluginInfo *plugin_info = service ? nm_vpn_plugin_info_list_find_by_service(vpn_plugins, service) : NULL;
    GError *error = NULL;
    NMVpnEditorPlugin *plugin = plugin_info ? nm_vpn_plugin_info_get_editor_plugin(plugin_info) : NULL;
    if (plugin_info && !plugin)
        plugin = nm_vpn_plugin_info_load_editor_plugin(plugin_info, &error);
    if (plugin_info && plugin && !nm_vpn_plugin_info_get_editor_plugin(plugin_info))
        nm_vpn_plugin_info_set_editor_plugin(plugin_info, plugin);
    if (plugin) {
        vpn_editing = nm_simple_connection_new_clone(c);
        vpn_editor = nm_vpn_editor_plugin_get_editor(plugin, vpn_editing, &error);
    }
    if (!vpn_editor) {
        g_autofree char *why = g_strdup_printf("No editor for this VPN type (%s) is installed%s%s.",
                                               service ? service : "unknown", error ? ": " : "", error ? error->message : "");
        fg_row(fg_group(body, "Connection"), why, NULL, NULL);
        g_clear_error(&error);
        return;
    }
    GtkWidget *widget = GTK_WIDGET(nm_vpn_editor_get_widget(vpn_editor));
    GtkWidget *holder = fg_group(body, vpn_kind(service));
    gtk_widget_set_margin_start(widget, 14);
    gtk_widget_set_margin_end(widget, 14);
    gtk_widget_set_margin_top(widget, 12);
    gtk_widget_set_margin_bottom(widget, 12);
    if (gtk_widget_get_parent(widget))
        gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(widget)), widget);
    gtk_box_pack_start(GTK_BOX(holder), widget, FALSE, FALSE, 0);
    g_signal_connect(vpn_editor, "changed", G_CALLBACK(editor_changed), NULL);
}

/* ---- The details page ---- */

static const char *sub_title(Sub s, NMConnection *c) {
    switch (s) {
    case SUB_SECURITY: return "Security";
    case SUB_IDENTITY: return "Identity";
    case SUB_IPV4: return "IPv4";
    case SUB_IPV6: return "IPv6";
    case SUB_VPN: return nm_connection_is_type(c, NM_SETTING_WIREGUARD_SETTING_NAME) ? "WireGuard" : "VPN";
    default: return "";
    }
}
static void sub_back(void) {
    shown = SUB_NONE;
    drop_editor();
}
static void open_sub(GtkButton *button, gpointer data) {
    (void)button;
    shown = GPOINTER_TO_INT(data);
    fg_rebuild();
}

static void subpage(GtkWidget *body, NMConnection *p) {
    if (shown == SUB_SECURITY || shown == SUB_VPN)
        ask_secrets(p);
    NMConnection *c = shown_connection(p);
    editing_base = p;
    fg_detail_header_from(sub_title(shown, c), nm_connection_get_id(p), sub_back);
    gboolean (*fill)(NMConnection *, GString *) = NULL;
    switch (shown) {
    case SUB_SECURITY:
        security_page(body, c);
        fill = security_fill;
        break;
    case SUB_IDENTITY:
        identity_page(body, c);
        fill = identity_fill;
        break;
    case SUB_IPV4:
    case SUB_IPV6:
        ip_page(body, c, shown == SUB_IPV4 ? AF_INET : AF_INET6);
        fill = ip_fill;
        break;
    case SUB_VPN:
        vpn_page(body, c);
        fill = vpn_fill;
        break;
    default:
        return;
    }
    apply_bar(body, p, fill);
}

/* Hides what the chosen options leave out, once the page is on screen. */
static gboolean settle(gpointer data) {
    (void)data;
    if (shown == SUB_SECURITY && (sec.mode || sec.wired_on))
        security_shown();
    else if ((shown == SUB_IPV4 || shown == SUB_IPV6) && ipw.method)
        ip_shown();
    return G_SOURCE_REMOVE;
}

/* The everyday switches save at once, as on macOS. */
static void quick_save(NMConnection *p, const char *what, GValue *value) {
    if (!NM_IS_REMOTE_CONNECTION(p))
        return;
    g_autoptr(NMConnection) copy = copy_of(NM_REMOTE_CONNECTION(p), FALSE);
    NMSettingConnection *sc = nm_connection_get_setting_connection(copy);
    if (g_str_equal(what, "all-users")) {
        g_object_set(sc, NM_SETTING_CONNECTION_PERMISSIONS, NULL, NULL);
        if (!g_value_get_boolean(value))
            nm_setting_connection_add_permission(sc, "user", g_get_user_name(), NULL);
    } else {
        g_object_set_property(G_OBJECT(sc), what, value);
    }
    save(NM_REMOTE_CONNECTION(p), copy);
}
static gboolean switched(GtkSwitch *s, gboolean state, gpointer data) {
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_BOOLEAN);
    g_value_set_boolean(&v, state);
    quick_save(g_object_get_data(G_OBJECT(s), "profile"), data, &v);
    g_value_unset(&v);
    return FALSE;
}
static void metered_chosen(GtkComboBox *box, gpointer data) {
    (void)data;
    GValue v = G_VALUE_INIT;
    g_value_init(&v, NM_TYPE_METERED);
    g_value_set_enum(&v, atoi(gtk_combo_box_get_active_id(box)));
    quick_save(g_object_get_data(G_OBJECT(box), "profile"), NM_SETTING_CONNECTION_METERED, &v);
    g_value_unset(&v);
}
static GtkWidget *quick_switch(NMConnection *p, const char *name, gboolean on, const char *what) {
    GtkWidget *s = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(s), on);
    atk_object_set_name(gtk_widget_get_accessible(s), name);
    g_object_set_data_full(G_OBJECT(s), "profile", g_object_ref(p), g_object_unref);
    g_signal_connect(s, "state-set", G_CALLBACK(switched), (gpointer)what);
    return s;
}

static char *joined_addresses(NMIPConfig *config, gboolean six) {
    GPtrArray *a = config ? nm_ip_config_get_addresses(config) : NULL;
    GString *s = g_string_new(NULL);
    for (guint i = 0; a && i < a->len; i++) {
        const char *text = nm_ip_address_get_address(g_ptr_array_index(a, i));
        if (six && g_str_has_prefix(text, "fe80") && a->len > 1)
            continue; /* the link-local address only when there is no other */
        g_string_append_printf(s, "%s%s", s->len ? "\n" : "", text);
    }
    return g_string_free(s, s->len == 0);
}
static char *nameservers(NMIPConfig *four, NMIPConfig *six) {
    GString *s = g_string_new(NULL);
    NMIPConfig *both[] = {four, six};
    for (guint k = 0; k < 2; k++) {
        const char *const *list = both[k] ? nm_ip_config_get_nameservers(both[k]) : NULL;
        for (guint i = 0; list && list[i]; i++)
            g_string_append_printf(s, "%s%s", s->len ? "\n" : "", list[i]);
    }
    return g_string_free(s, s->len == 0);
}

static const char *strength_word(guint8 strength) {
    return strength > 75 ? "Excellent" : strength > 50 ? "Good" : strength > 25 ? "OK" : "Weak";
}

static void info_group(GtkWidget *body, Page page, NMConnection *p, NMActiveConnection *a, NMDevice *d) {
    GtkWidget *card = fg_group(body, "Details");
    if (!d && a) {
        const GPtrArray *devices = nm_active_connection_get_devices(a);
        d = devices && devices->len ? g_ptr_array_index(devices, 0) : NULL;
    }
    gboolean up = a && nm_active_connection_get_state(a) == NM_ACTIVE_CONNECTION_STATE_ACTIVATED;
    if (page == WIFI && d && NM_IS_DEVICE_WIFI(d) && up) {
        NMAccessPoint *ap = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(d));
        if (ap) {
            g_autofree char *strength = g_strdup_printf("%s (%u%%)", strength_word(nm_access_point_get_strength(ap)),
                                                        nm_access_point_get_strength(ap));
            info(card, "Signal strength", strength);
            guint32 rate = nm_device_wifi_get_bitrate(NM_DEVICE_WIFI(d));
            g_autofree char *speed = rate ? g_strdup_printf("%u Mb/s", rate / 1000) : NULL;
            info(card, "Link speed", speed);
            info(card, "Security", ap_security(ap));
            guint32 freq = nm_access_point_get_frequency(ap);
            g_autofree char *band = freq ? g_strdup_printf("%s GHz, channel %u", freq > 5900 ? "6" : freq > 4000 ? "5" : "2.4",
                                                           nm_utils_wifi_freq_to_channel(freq))
                                         : NULL;
            info(card, "Frequency", band);
        }
    } else if (d && NM_IS_DEVICE_ETHERNET(d) && up) {
        guint32 speed = nm_device_ethernet_get_speed(NM_DEVICE_ETHERNET(d));
        g_autofree char *text = speed ? g_strdup_printf("%u Mb/s", speed) : NULL;
        info(card, "Link speed", text);
    }
    if (up) {
        NMIPConfig *four = nm_active_connection_get_ip4_config(a), *six = nm_active_connection_get_ip6_config(a);
        g_autofree char *v4 = joined_addresses(four, FALSE);
        g_autofree char *v6 = joined_addresses(six, TRUE);
        info(card, "IPv4 address", v4);
        info(card, "IPv6 address", v6);
        if (d && page != VPN)
            info(card, "Hardware address", nm_device_get_hw_address(d));
        const char *router = four ? nm_ip_config_get_gateway(four) : NULL;
        if (!router || !*router)
            router = six ? nm_ip_config_get_gateway(six) : NULL;
        info(card, "Router", router);
        g_autofree char *dns = nameservers(four, six);
        info(card, "DNS", dns);
    } else if (d && page != VPN) {
        info(card, "Hardware address", nm_device_get_hw_address(d));
    }
    if (p && page == VPN) {
        NMSettingVpn *v = nm_connection_get_setting_vpn(p);
        if (v) {
            const char *service = nm_setting_vpn_get_service_type(v);
            info(card, "Type", vpn_kind(service));
            const char *gateway = nm_setting_vpn_get_data_item(v, "remote");
            if (!gateway)
                gateway = nm_setting_vpn_get_data_item(v, "gateway");
            info(card, "Server", gateway);
        } else {
            NMSettingWireGuard *wg = NM_SETTING_WIREGUARD(nm_connection_get_setting(p, NM_TYPE_SETTING_WIREGUARD));
            info(card, "Type", "WireGuard");
            if (wg && nm_setting_wireguard_get_peers_len(wg))
                info(card, "Server", nm_wireguard_peer_get_endpoint(nm_setting_wireguard_get_peer(wg, 0)));
        }
    }
    if (p && !up) {
        guint64 when = nm_setting_connection_get_timestamp(nm_connection_get_setting_connection(p));
        g_autofree char *text = NULL;
        if (when) {
            g_autoptr(GDateTime) t = g_date_time_new_from_unix_local((gint64)when);
            text = g_date_time_format(t, "%e %B %Y, %H:%M");
        }
        info(card, "Last connected", text ? g_strstrip(text) : "Never");
    }
    GList *rows = gtk_container_get_children(GTK_CONTAINER(card));
    if (!rows)
        gtk_widget_destroy(gtk_widget_get_parent(card));
    g_list_free(rows);
}

static void settings_row(GtkWidget *card, Sub s, const char *icon, const char *tint, const char *title, const char *detail) {
    GtkWidget *r = fg_icon_row(card, fg_tile(icon, tint), title, detail, fg_chevron(), TRUE);
    g_signal_connect(r, "clicked", G_CALLBACK(open_sub), GINT_TO_POINTER(s));
}

void fg_nm_details(GtkWidget *body, Page page, NMConnection *p, NMActiveConnection *a, NMDevice *d,
                   void (*close)(void)) {
    fg_on_leave(close); /* another page leaves the details, as before */
    if (p && shown_uuid && g_strcmp0(shown_uuid, nm_connection_get_uuid(p)) != 0)
        fg_nm_details_reset();
    if (p && shown != SUB_NONE && NM_IS_REMOTE_CONNECTION(p)) {
        subpage(body, p);
        g_idle_add(settle, NULL);
        return;
    }
    shown = SUB_NONE;
    drop_editor();
    if (p) {
        g_free(shown_uuid);
        shown_uuid = g_strdup(nm_connection_get_uuid(p));
    }
    const char *title = p ? nm_connection_get_id(p) : "Ethernet";
    fg_detail_header(title, close);
    const char *icon = page == WIFI ? "network-wireless-symbolic" : page == VPN ? "network-vpn-symbolic" : "network-wired-symbolic";
    GtkWidget *card = fg_group(body, "Status");
    GtkWidget *tile = fg_tile(icon, a ? "active" : NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-large");
    const char *state = !a ? "Not connected"
                        : nm_active_connection_get_state(a) == NM_ACTIVE_CONNECTION_STATE_ACTIVATED ? "Connected"
                                                                                                      : "Connecting…";
    fg_icon_row(card, tile, title, state, fg_nm_action(a, p, d, NULL), FALSE);
    info_group(body, page, p, a, d);
    if (!p || !NM_IS_REMOTE_CONNECTION(p))
        return;

    NMSettingConnection *sc = nm_connection_get_setting_connection(p);
    GtkWidget *options = fg_group(body, "Options");
    fg_row(options, "Connect automatically", "Join this network whenever it is available.",
           quick_switch(p, "Connect automatically", nm_setting_connection_get_autoconnect(sc), NM_SETTING_CONNECTION_AUTOCONNECT));
    if (page != VPN) {
        static const Choice metered[] = {{"0", "Automatic"}, {"1", "Yes"}, {"2", "No"}};
        g_autofree char *now = g_strdup_printf("%d", (int)nm_setting_connection_get_metered(sc));
        int value = atoi(now);
        if (value == NM_METERED_GUESS_YES)
            g_free(now), now = g_strdup("1");
        else if (value == NM_METERED_GUESS_NO)
            g_free(now), now = g_strdup("2");
        GtkWidget *combo = gtk_combo_box_text_new();
        for (guint i = 0; i < G_N_ELEMENTS(metered); i++)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), metered[i].id, metered[i].label);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), now);
        g_object_set_data_full(G_OBJECT(combo), "profile", g_object_ref(p), g_object_unref);
        g_signal_connect(combo, "changed", G_CALLBACK(metered_chosen), NULL);
        fg_row(options, "Metered connection", "Apps and updates hold back large downloads, as on a phone's hotspot.", combo);
    }
    fg_row(options, "Available to all users", "Others who use this computer can connect to it too.",
           quick_switch(p, "Available to all users", nm_setting_connection_get_num_permissions(sc) == 0, "all-users"));

    GtkWidget *more = fg_group(body, "Settings");
    if (nm_connection_get_setting_wireless(p)) {
        const char *mode = wifi_mode(p);
        settings_row(more, SUB_SECURITY, "channel-secure-symbolic", "orange", "Security",
                     label_for(wifi_security, G_N_ELEMENTS(wifi_security), mode));
    } else if (nm_connection_get_setting_wired(p)) {
        NMSetting8021x *x8 = nm_connection_get_setting_802_1x(p);
        settings_row(more, SUB_SECURITY, "channel-secure-symbolic", "orange", "Security",
                     x8 ? "802.1X" : "None");
    }
    if (nm_connection_is_type(p, NM_SETTING_VPN_SETTING_NAME) || nm_connection_is_type(p, NM_SETTING_WIREGUARD_SETTING_NAME))
        settings_row(more, SUB_VPN, "network-vpn-symbolic", "blue",
                     nm_connection_is_type(p, NM_SETTING_WIREGUARD_SETTING_NAME) ? "WireGuard" : "VPN",
                     "Server, sign-in and the VPN type's own options");
    if (nm_connection_get_setting_wireless(p) || nm_connection_get_setting_wired(p)) {
        const char *cloned = cloned_of(p);
        settings_row(more, SUB_IDENTITY, "computer-symbolic", "gray", "Identity",
                     label_for(cloned_choices, G_N_ELEMENTS(cloned_choices), cloned ? cloned : ""));
    }
    settings_row(more, SUB_IPV4, "network-workgroup-symbolic", "teal", "IPv4",
                 label_for(ip4_methods, G_N_ELEMENTS(ip4_methods), ip_method(p, AF_INET)));
    settings_row(more, SUB_IPV6, "network-workgroup-symbolic", "indigo", "IPv6",
                 label_for(ip6_methods, G_N_ELEMENTS(ip6_methods), ip_method(p, AF_INET6)));

    GtkWidget *forget = fg_nm_forget_button(p);
    gtk_button_set_label(GTK_BUTTON(forget), page == WIFI ? "Forget This Network…" : page == VPN ? "Remove VPN…"
                                                                                                : "Remove Connection…");
    gtk_style_context_add_class(gtk_widget_get_style_context(forget), "destructive-action");
    fg_row(fg_group(body, "Saved settings"), page == WIFI ? "Forget this network" : "Remove this connection",
           page == WIFI ? "Its password and settings are removed. Joining again asks for the password."
                        : "Its settings are removed from this computer.",
           forget);
}

/* ---- System proxy: GNOME's proxy keys, read by Firefox and others; the session also exports a manual
 * proxy as http_proxy and friends at login. ---- */

static GSettings *proxy_settings(void) {
    static GSettings *proxy;
    static gboolean looked;
    if (!looked) {
        looked = TRUE;
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.gnome.system.proxy", TRUE) : NULL;
        if (schema)
            proxy = g_settings_new("org.gnome.system.proxy");
    }
    return proxy;
}
static const char *proxy_mode_name(const char *mode) {
    return g_strcmp0(mode, "manual") == 0 ? "Manual" : g_strcmp0(mode, "auto") == 0 ? "Automatic" : "Off";
}

void fg_nm_proxy_row(GtkWidget *body, void (*open)(GtkButton *, gpointer)) {
    GSettings *proxy = proxy_settings();
    if (!proxy)
        return;
    g_autofree char *mode = g_settings_get_string(proxy, "mode");
    GtkWidget *card = fg_group(body, "Proxy");
    GtkWidget *r = fg_icon_row(card, fg_tile("preferences-system-network-proxy-symbolic", "gray"), "Proxy",
                               proxy_mode_name(mode), fg_chevron(), TRUE);
    g_signal_connect(r, "clicked", G_CALLBACK(open), NULL);
}

static struct {
    GtkWidget *auto_card, *manual_card, *ignore_card;
} pw;
static void proxy_shown(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *mode = gtk_combo_box_get_active_id(box);
    vis_group(pw.auto_card, g_strcmp0(mode, "auto") == 0);
    vis_group(pw.manual_card, g_strcmp0(mode, "manual") == 0);
    vis_group(pw.ignore_card, g_strcmp0(mode, "manual") == 0);
}
static gboolean proxy_settle(gpointer data) {
    proxy_shown(data, NULL);
    g_object_unref(data);
    return G_SOURCE_REMOVE;
}
static gboolean hosts_to_text(GValue *value, GVariant *variant, gpointer data) {
    (void)data;
    g_autofree const char **hosts = g_variant_get_strv(variant, NULL);
    g_autofree char *text = join_strings(hosts, ", ");
    g_value_set_string(value, text);
    return TRUE;
}
static GVariant *text_to_hosts(const GValue *value, const GVariantType *type, gpointer data) {
    (void)type;
    (void)data;
    g_auto(GStrv) parts = g_strsplit_set(g_value_get_string(value), ", ", -1);
    GPtrArray *hosts = g_ptr_array_new();
    for (char **p = parts; *p; p++)
        if (**p)
            g_ptr_array_add(hosts, *p);
    GVariant *v = g_variant_new_strv((const char *const *)hosts->pdata, hosts->len);
    g_ptr_array_free(hosts, TRUE);
    return v;
}
static void server_row(GtkWidget *card, GSettings *proxy, const char *child, const char *title, const char *placeholder) {
    GSettings *server = g_settings_get_child(proxy, child);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    g_autofree char *host_name = g_strdup_printf("%s host", title);
    g_autofree char *port_name = g_strdup_printf("%s port", title);
    GtkWidget *host = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(host), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(host), 22);
    atk_object_set_name(gtk_widget_get_accessible(host), host_name);
    GtkWidget *port = gtk_spin_button_new_with_range(0, 65535, 1);
    gtk_entry_set_width_chars(GTK_ENTRY(port), 6);
    atk_object_set_name(gtk_widget_get_accessible(port), port_name);
    g_settings_bind(server, "host", host, "text", G_SETTINGS_BIND_DEFAULT);
    g_settings_bind(server, "port", port, "value", G_SETTINGS_BIND_DEFAULT);
    g_object_set_data_full(G_OBJECT(box), "settings", server, g_object_unref);
    gtk_box_pack_start(GTK_BOX(box), host, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), port, FALSE, FALSE, 0);
    fg_row(card, title, NULL, box);
}

void fg_nm_proxy_page(GtkWidget *body, void (*close)(void)) {
    fg_detail_header("Proxy", close);
    fg_on_leave(close);
    proxy_open = TRUE;
    GSettings *proxy = proxy_settings();
    if (!proxy) {
        fg_row(fg_group(body, "Proxy"), "Proxy settings are not available", "Install gsettings-desktop-schemas.", NULL);
        return;
    }
    GtkWidget *card = fg_group(body, "Proxy");
    GtkWidget *mode = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(mode), "none", "Off");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(mode), "manual", "Manual");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(mode), "auto", "Automatic");
    g_settings_bind(proxy, "mode", mode, "active-id", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Proxy", "Send web traffic through a proxy server.", mode);

    pw.auto_card = fg_group(body, "Automatic");
    GtkWidget *url = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(url), "http://proxy.example.com/proxy.pac");
    gtk_entry_set_width_chars(GTK_ENTRY(url), 30);
    g_settings_bind(proxy, "autoconfig-url", url, "text", G_SETTINGS_BIND_DEFAULT);
    fg_row(pw.auto_card, "Configuration URL", "Leave it empty to find the proxy on the network (WPAD).", url);

    pw.manual_card = fg_group(body, "Servers");
    server_row(pw.manual_card, proxy, "http", "HTTP", "proxy.example.com");
    server_row(pw.manual_card, proxy, "https", "HTTPS", "proxy.example.com");
    server_row(pw.manual_card, proxy, "ftp", "FTP", "proxy.example.com");
    server_row(pw.manual_card, proxy, "socks", "SOCKS", "socks.example.com");
    pw.ignore_card = fg_group(body, "Exceptions");
    GtkWidget *ignore = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(ignore), 30);
    g_settings_bind_with_mapping(proxy, "ignore-hosts", ignore, "text", G_SETTINGS_BIND_DEFAULT, hosts_to_text,
                                 text_to_hosts, NULL, NULL);
    fg_row(pw.ignore_card, "Ignore hosts", "Reached directly. Separate them with commas.", ignore);
    hint(body, "Apps opened after you next log in use a manual proxy. Firefox and other apps that read the system "
               "proxy settings follow them right away, including an automatic one.");
    g_signal_connect(mode, "changed", G_CALLBACK(proxy_shown), NULL);
    g_idle_add(proxy_settle, g_object_ref(mode));
}
