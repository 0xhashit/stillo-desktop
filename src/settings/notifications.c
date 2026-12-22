/* Notifications: do not disturb, privacy of pop-up text, banners, each app's choices and the history kept
 * by dunst. The shell lists an app in notification-apps when it first notifies and turns the choices made
 * here into dunst rules (src/shell/banners.c). */
#include "settings.h"
#include "notification-apps.h"

#include <stdlib.h>

#define DUNST "org.freedesktop.Notifications"
#define DUNST_PATH "/org/freedesktop/Notifications"
#define DUNST_CMD "org.dunstproject.cmd0"
#define PRIVATE_RULE "stillo-private"
#define HISTORY_SHOWN 25

static GSettings *prefs;
static guint watch_id;
static char *chosen_app;  /* notification-apps key of the app whose page is open, or NULL */
static gboolean per_app;  /* the schema has notification-apps */

static GVariant *dunst_call(const char *method, GVariant *args, const GVariantType *reply, GError **error) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, error);
    if (!bus) return NULL;
    GVariant *result = g_dbus_connection_call_sync(bus, DUNST, DUNST_PATH, DUNST_CMD, method, args, reply,
                                                   G_DBUS_CALL_FLAGS_NONE, 2000, NULL, error);
    g_object_unref(bus);
    return result;
}

static void dunst_do(const char *method, GVariant *args) {
    GError *error = NULL;
    GVariant *result = dunst_call(method, args, NULL, &error);
    if (result) g_variant_unref(result);
    else {
        char *message = g_strdup_printf("The notification service did not respond: %s", error->message);
        fg_error(message);
        g_free(message);
        g_error_free(error);
    }
}

static int dunst_paused(void) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return -1;
    GVariant *result = g_dbus_connection_call_sync(bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", DUNST_CMD, "paused"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    g_object_unref(bus);
    if (!result) return -1;
    GVariant *value;
    g_variant_get(result, "(v)", &value);
    int paused = g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) ? g_variant_get_boolean(value) : -1;
    g_variant_unref(value);
    g_variant_unref(result);
    return paused;
}

static void set_paused(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec;
    (void)data;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    GError *error = NULL;
    GVariant *result = g_dbus_connection_call_sync(bus, DUNST, DUNST_PATH, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", DUNST_CMD, "paused", g_variant_new_boolean(gtk_switch_get_active(toggle))),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
    g_object_unref(bus);
    if (result) g_variant_unref(result);
    else {
        fg_error(error->message);
        g_error_free(error);
    }
}

/* The rule is defined, disabled, in Stillo's dunstrc. The session enables it at login when content is hidden. */
static void set_content(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec;
    (void)data;
    gboolean show = gtk_switch_get_active(toggle);
    g_settings_set_boolean(prefs, "notification-content", show);
    dunst_do("RuleEnable", g_variant_new("(si)", PRIVATE_RULE, show ? 0 : 1));
}

static void show_again(GtkButton *button, gpointer data) {
    (void)button;
    dunst_do("NotificationPopHistory", g_variant_new("(u)", GPOINTER_TO_UINT(data)));
    fg_refresh_later();
}

static void forget(GtkButton *button, gpointer data) {
    (void)button;
    dunst_do("NotificationRemoveFromHistory", g_variant_new("(u)", GPOINTER_TO_UINT(data)));
    fg_refresh_later();
}

static void clear_history(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_OTHER,
                                            GTK_BUTTONS_NONE, "Clear notification history?");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask),
                                             "Past notifications are removed. This cannot be undone.");
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "_Cancel", GTK_RESPONSE_CANCEL, "C_lear", GTK_RESPONSE_ACCEPT, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(
        gtk_dialog_get_widget_for_response(GTK_DIALOG(ask), GTK_RESPONSE_ACCEPT)), "destructive-action");
    if (gtk_dialog_run(GTK_DIALOG(ask)) == GTK_RESPONSE_ACCEPT) {
        dunst_do("NotificationClearHistory", NULL);
        fg_refresh_later();
    }
    gtk_widget_destroy(ask);
}

static const char *text_of(GVariant *entry, const char *key) {
    GVariant *value = g_variant_lookup_value(entry, key, G_VARIANT_TYPE_STRING);
    if (!value) return "";
    const char *text = g_variant_get_string(value, NULL);
    g_variant_unref(value); /* the string stays owned by the parent entry */
    return text;
}

static char *age_of(GVariant *entry) {
    gint64 stamp = 0;
    if (!g_variant_lookup(entry, "timestamp", "x", &stamp) || stamp <= 0) return g_strdup("");
    gint64 seconds = (g_get_monotonic_time() - stamp) / G_USEC_PER_SEC;
    if (seconds < 60) return g_strdup("just now");
    if (seconds < 3600) return g_strdup_printf("%" G_GINT64_FORMAT " min ago", seconds / 60);
    if (seconds < 86400) return g_strdup_printf("%" G_GINT64_FORMAT " h ago", seconds / 3600);
    return g_strdup_printf("%" G_GINT64_FORMAT " d ago", seconds / 86400);
}

/* Pango markup is stripped from bodies so a sender cannot style or hide text in Settings. */
static char *plain(const char *text) {
    char *stripped = NULL;
    if (!pango_parse_markup(text, -1, 0, NULL, &stripped, NULL, NULL)) stripped = g_strdup(text);
    char *flat = g_strdelimit(stripped, "\n\t", ' ');
    if (g_utf8_strlen(flat, -1) > 120) {
        char *cut = g_utf8_substring(flat, 0, 117);
        g_free(flat);
        flat = g_strconcat(cut, "…", NULL);
        g_free(cut);
    }
    return flat;
}

static void history(GtkWidget *body) {
    GError *error = NULL;
    GVariant *result = dunst_call("NotificationListHistory", NULL, G_VARIANT_TYPE("(aa{sv})"), &error);
    GtkWidget *group = fg_group(body, "History");
    if (!result) {
        char *detail = g_strdup_printf("The notification service is not running (%s).", error->message);
        fg_row(group, "History unavailable", detail, NULL);
        g_free(detail);
        g_error_free(error);
        return;
    }
    GVariant *list = g_variant_get_child_value(result, 0);
    gsize count = g_variant_n_children(list);
    if (count == 0) fg_row(group, "No notifications", "Notifications you dismiss or miss are kept here.", NULL);
    for (gsize i = 0; i < count && i < HISTORY_SHOWN; ++i) {
        GVariant *entry = g_variant_get_child_value(list, i);
        gint32 id = 0;
        g_variant_lookup(entry, "id", "i", &id);
        char *summary = plain(text_of(entry, "summary"));
        char *message = plain(text_of(entry, "body"));
        char *age = age_of(entry);
        const char *app = text_of(entry, "appname");
        char *detail = *message ? g_strdup_printf("%s · %s\n%s", *app ? app : "Unknown app", age, message)
                                : g_strdup_printf("%s · %s", *app ? app : "Unknown app", age);
        GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *again = gtk_button_new_with_label("Show");
        gtk_widget_set_tooltip_text(again, "Show this notification again, with its actions");
        g_signal_connect(again, "clicked", G_CALLBACK(show_again), GUINT_TO_POINTER((guint)id));
        GtkWidget *remove = gtk_button_new_from_icon_name("edit-delete-symbolic", GTK_ICON_SIZE_BUTTON);
        gtk_widget_set_tooltip_text(remove, "Remove from history");
        char *remove_name = g_strdup_printf("Remove %s", summary);
        atk_object_set_name(gtk_widget_get_accessible(remove), remove_name);
        g_free(remove_name);
        g_signal_connect(remove, "clicked", G_CALLBACK(forget), GUINT_TO_POINTER((guint)id));
        gtk_box_pack_start(GTK_BOX(buttons), again, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(buttons), remove, FALSE, FALSE, 0);
        fg_row(group, *summary ? summary : "(no title)", detail, buttons);
        char *show_name = g_strdup_printf("Show %s", *summary ? summary : "(no title)");
        atk_object_set_name(gtk_widget_get_accessible(again), show_name);
        g_free(show_name);
        g_free(detail);
        g_free(age);
        g_free(message);
        g_free(summary);
        g_variant_unref(entry);
    }
    if (count) {
        GtkWidget *clear = gtk_button_new_with_label("Clear history…");
        char *detail = g_strdup_printf("%zu kept by the notification service.", (size_t)count);
        fg_row(fg_group(body, "Manage"), "Clear history", detail, clear);
        g_free(detail);
        g_signal_connect(clear, "clicked", G_CALLBACK(clear_history), NULL);
    }
    g_variant_unref(list);
    g_variant_unref(result);
}

static void dunst_changed(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                          const char *signal, GVariant *parameters, gpointer data) {
    (void)bus, (void)sender, (void)path, (void)interface, (void)signal, (void)parameters, (void)data;
    if (fg_settings_page == NOTIFICATIONS) fg_refresh_later();
}

/* ---- Banners: duration, position and style, written for dunst by stillo-shell ---- */

static void choice_toggled(GtkToggleButton *button, gpointer key) {
    if (!gtk_toggle_button_get_active(button)) return;
    g_settings_set_string(prefs, key, g_object_get_data(G_OBJECT(button), "fg-value"));
}

static GtkWidget *style_preview(const char *style) {
    GtkWidget *banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    char *css = g_strdup_printf("fg-banner-%s", style);
    gtk_style_context_add_class(gtk_widget_get_style_context(banner), "fg-banner");
    gtk_style_context_add_class(gtk_widget_get_style_context(banner), css);
    g_free(css);
    gtk_widget_set_valign(banner, GTK_ALIGN_CENTER);
    if (!g_str_equal(style, "minimal")) {
        GtkWidget *icon = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(icon), "fg-banner-icon");
        gtk_widget_set_valign(icon, g_str_equal(style, "compact") ? GTK_ALIGN_CENTER : GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(banner), icon, FALSE, FALSE, 0);
    }
    GtkWidget *lines = gtk_box_new(g_str_equal(style, "compact") ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(lines, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(banner), lines, TRUE, TRUE, 0);
    /* Every style but Compact names the app above the title. */
    for (int i = g_str_equal(style, "compact") ? 1 : 0; i < 3; i++) {
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(line),
                                    i == 0 ? "fg-banner-app" : i == 1 ? "fg-banner-title" : "fg-banner-body");
        if (g_str_equal(style, "minimal")) gtk_widget_set_halign(line, GTK_ALIGN_CENTER);
        else gtk_widget_set_halign(line, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(lines), line, FALSE, FALSE, 0);
    }
    return banner;
}

static GtkWidget *style_picker(void) {
    static const char *styles[][2] = {{"standard", "Standard"}, {"compact", "Compact"},
                                      {"accent", "Accent"}, {"minimal", "Minimal"}};
    char *current = g_settings_get_string(prefs, "notification-style");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_set_homogeneous(GTK_BOX(row), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-banner-styles");
    GSList *group = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(styles); i++) {
        GtkWidget *button = gtk_radio_button_new(group);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(button));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-banner-choice");
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_box_pack_start(GTK_BOX(box), style_preview(styles[i][0]), TRUE, TRUE, 0);
        GtkWidget *name = gtk_label_new(styles[i][1]);
        gtk_style_context_add_class(gtk_widget_get_style_context(name), "fg-detail");
        gtk_box_pack_start(GTK_BOX(box), name, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), box);
        char *a11y = g_strdup_printf("%s banner style", styles[i][1]);
        atk_object_set_name(gtk_widget_get_accessible(button), a11y);
        g_free(a11y);
        g_object_set_data(G_OBJECT(button), "fg-value", (gpointer)styles[i][0]);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), g_str_equal(current, styles[i][0]));
        g_signal_connect(button, "toggled", G_CALLBACK(choice_toggled), "notification-style");
        gtk_box_pack_start(GTK_BOX(row), button, TRUE, TRUE, 0);
    }
    g_free(current);
    return row;
}

/* A small screen with a dot in each place a banner can appear. */
static GtkWidget *position_picker(void) {
    static const char *places[][2] = {{"top-left", "Top left"}, {"top-center", "Top center"},
                                      {"top-right", "Top right"}, {"bottom-left", "Bottom left"},
                                      {"bottom-center", "Bottom center"}, {"bottom-right", "Bottom right"}};
    char *current = g_settings_get_string(prefs, "notification-position");
    GtkWidget *screen = gtk_grid_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(screen), "fg-banner-screen");
    gtk_grid_set_column_homogeneous(GTK_GRID(screen), TRUE);
    gtk_grid_set_row_spacing(GTK_GRID(screen), 26);
    gtk_widget_set_halign(screen, GTK_ALIGN_END);
    GSList *group = NULL;
    for (gsize i = 0; i < G_N_ELEMENTS(places); i++) {
        GtkWidget *button = gtk_radio_button_new(group);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(button));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-banner-spot");
        gtk_widget_set_tooltip_text(button, places[i][1]);
        atk_object_set_name(gtk_widget_get_accessible(button), places[i][1]);
        gtk_widget_set_halign(button, i % 3 == 0 ? GTK_ALIGN_START : i % 3 == 1 ? GTK_ALIGN_CENTER : GTK_ALIGN_END);
        g_object_set_data(G_OBJECT(button), "fg-value", (gpointer)places[i][0]);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), g_str_equal(current, places[i][0]));
        g_signal_connect(button, "toggled", G_CALLBACK(choice_toggled), "notification-position");
        gtk_grid_attach(GTK_GRID(screen), button, (int)i % 3, (int)i / 3, 1, 1);
    }
    g_free(current);
    return screen;
}

static void duration_changed(GtkComboBox *combo, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(combo);
    if (id) g_settings_set_int(prefs, "notification-timeout", atoi(id));
}

static void banners(GtkWidget *body) {
    GtkWidget *group = fg_group(body, "Banners");
    GSettingsSchema *schema = NULL;
    g_object_get(prefs, "settings-schema", &schema, NULL);
    gboolean available = schema && g_settings_schema_has_key(schema, "notification-style");
    if (schema) g_settings_schema_unref(schema);
    if (!available) {
        fg_row(group, "Banner settings unavailable", "Reinstall Stillo to update its settings schema.", NULL);
        return;
    }
    GtkWidget *styles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(styles), "fg-row");
    GtkWidget *title = gtk_label_new("Style");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_box_pack_start(GTK_BOX(styles), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(styles), style_picker(), FALSE, FALSE, 0);
    if (!fg_indexing()) fg_card_add(group, styles);
    fg_row(group, "Position", "Where banners appear on the display you are using.", position_picker());
    GtkWidget *duration = gtk_combo_box_text_new();
    static const char *times[][2] = {{"3", "3 seconds"}, {"5", "5 seconds"}, {"8", "8 seconds"},
                                     {"12", "12 seconds"}, {"20", "20 seconds"}, {"0", "Until dismissed"}};
    for (gsize i = 0; i < G_N_ELEMENTS(times); i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(duration), times[i][0], times[i][1]);
    char *now = g_strdup_printf("%d", g_settings_get_int(prefs, "notification-timeout"));
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(duration), now)) {
        char *label = g_strdup_printf("%s seconds", now);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(duration), now, label);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(duration), now);
        g_free(label);
    }
    g_free(now);
    g_signal_connect(duration, "changed", G_CALLBACK(duration_changed), NULL);
    fg_row(group, "Show banners for", "Then they move to the notification center under the clock.", duration);
    GtkWidget *sticky = gtk_switch_new();
    g_settings_bind(prefs, "notification-critical-sticky", sticky, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(group, "Keep urgent alerts on screen", "Critical alerts, such as a low battery, stay until you close them.",
           sticky);
    GSettingsSchema *hover_schema = NULL;
    g_object_get(prefs, "settings-schema", &hover_schema, NULL);
    if (hover_schema && g_settings_schema_has_key(hover_schema, "notification-hover")) {
        GtkWidget *hover = gtk_combo_box_text_new();
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(hover), "dismiss", "Dismiss it");
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(hover), "none", "Let it time out");
        g_settings_bind(prefs, "notification-hover", hover, "active-id", G_SETTINGS_BIND_DEFAULT);
        fg_row(group, "When the pointer rests on a banner",
               "Dismiss it closes the banner after about a second. A click before then works as usual.",
               hover);
    }
    if (hover_schema) g_settings_schema_unref(hover_schema);

    GtkWidget *center = fg_group(body, "Notification center");
    GtkWidget *width = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 340, 720, 10);
    gtk_scale_set_draw_value(GTK_SCALE(width), FALSE);
    gtk_range_set_round_digits(GTK_RANGE(width), 0);
    gtk_scale_add_mark(GTK_SCALE(width), 400, GTK_POS_BOTTOM, NULL);
    gtk_widget_set_size_request(width, 220, -1);
    g_settings_bind(prefs, "notification-center-width", gtk_range_get_adjustment(GTK_RANGE(width)), "value",
                    G_SETTINGS_BIND_DEFAULT);
    fg_row(center, "Width", "Or drag a side edge of the notification center. The mark is the default.", width);
    GtkWidget *read = gtk_switch_new();
    g_settings_bind(prefs, "notification-clear-when-read", read, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(center, "Clear when the app is in front",
           "Notifications leave the center once you switch to their app. Ones an app withdraws always leave.", read);
}

/* ---- Apps: each app that has notified, and what it may do ---- */

void fg_notifications_select(const char *key) {
    g_free(chosen_app);
    chosen_app = g_strdup(key);
}

static void close_app(void) {
    g_clear_pointer(&chosen_app, g_free);
}

static void open_sub(const char *sub) {
    fg_notifications_select(sub);
}

static void open_app(GtkButton *button, gpointer data) {
    (void)button;
    fg_notifications_select(data);
    fg_rebuild();
}

/* The app's own icon, the size of the tiles beside other rows. */
static GtkWidget *app_icon(const FgNoteApp *app, int size) {
    GIcon *icon = fg_note_app_icon(app);
    GtkWidget *image;
    if (icon) {
        image = gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND);
        g_object_unref(icon);
    } else {
        image = gtk_image_new_from_icon_name(g_str_equal(app->appname, "Valent") ? "phone-symbolic"
                                             : "preferences-system-notifications-symbolic", GTK_ICON_SIZE_DND);
    }
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    gtk_widget_set_valign(image, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(image), "fg-note-app-icon");
    return image;
}

static char *app_summary(const FgNoteApp *app) {
    if (!app->allow) return g_strdup("Muted");
    GPtrArray *words = g_ptr_array_new();
    g_ptr_array_add(words, app->banners ? "Banners" : "Notification Center only");
    if (app->sound && g_settings_get_boolean(prefs, "notification-sound")) g_ptr_array_add(words, "Sound");
    if (!app->previews) g_ptr_array_add(words, "No previews");
    g_ptr_array_add(words, NULL);
    char *text = g_strjoinv(" · ", (char **)words->pdata);
    g_ptr_array_unref(words);
    return text;
}

static void choice_switched(GtkSwitch *toggle, GParamSpec *spec, gpointer field) {
    (void)spec;
    if (!chosen_app) return;
    fg_note_app_set(prefs, chosen_app, field, gtk_switch_get_active(toggle));
    fg_refresh_later(); /* the rows below follow "Allow notifications" */
}

static GtkWidget *choice_switch(gboolean on, const char *field, gboolean usable) {
    GtkWidget *toggle = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(toggle), on);
    gtk_widget_set_sensitive(toggle, usable);
    g_signal_connect(toggle, "notify::active", G_CALLBACK(choice_switched), (gpointer)field);
    return toggle;
}

static void forget_app(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    if (!chosen_app) return;
    fg_note_app_forget(prefs, chosen_app);
    close_app();
    fg_rebuild();
}

static void app_page(GtkWidget *body, const FgNoteApp *app) {
    fg_detail_header(app->name, close_app);
    GtkWidget *card = fg_group(body, "Notifications");
    char *about = g_str_has_prefix(app->key, "name:")
        ? g_strdup_printf("%s sends them as “%s”.", app->name, app->appname)
        : g_strdup_printf("%s sends them as “%s” (%s).", app->name, app->appname, app->key);
    GtkWidget *allow = choice_switch(app->allow, "allow", TRUE);
    fg_icon_row(card, app_icon(app, 40), "Allow notifications", about, allow, FALSE);
    g_free(about);

    card = fg_group(body, "Alerts");
    fg_row(card, "Show banners", "When off, notifications go quietly to the notification center under the clock.",
           choice_switch(app->banners, "banners", app->allow));
    gboolean sounds = g_settings_get_boolean(prefs, "notification-sound");
    fg_row(card, "Play sound", sounds ? "A short alert sound when a notification arrives."
                                      : "Sounds are off for every app. Turn on Play sound under Pop-ups first.",
           choice_switch(app->sound, "sound", app->allow && sounds));
    fg_row(card, "Show previews", "When off, banners name only the app, not what the notification says.",
           choice_switch(app->previews, "previews", app->allow));
    GtkWidget *hint = gtk_label_new(app->allow ? "Changes apply to the next notification from this app."
                                               : "This app is muted: new notifications are dropped without a banner, "
                                                 "a sound or an entry in the notification center.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);

    GtkWidget *forget = gtk_button_new_with_label("Remove");
    g_signal_connect(forget, "clicked", G_CALLBACK(forget_app), NULL);
    fg_row(fg_group(body, "Manage"), "Remove from the list",
           "Forgets these choices. The app is listed again the next time it notifies.", forget);
}

static void apps_group(GtkWidget *body) {
    GtkWidget *group = fg_group(body, "Apps");
    g_autoptr(GPtrArray) apps = fg_note_apps_list(prefs);
    if (!apps->len) {
        fg_row(group, "No apps yet", "Apps appear here after they send their first notification.", NULL);
        return;
    }
    for (guint i = 0; i < apps->len; i++) {
        FgNoteApp *app = g_ptr_array_index(apps, i);
        char *detail = app_summary(app);
        GtkWidget *button = fg_icon_row(group, app_icon(app, 28), app->name, detail, fg_chevron(), TRUE);
        g_free(detail);
        g_object_set_data_full(G_OBJECT(button), "fg-key", g_strdup(app->key), g_free);
        g_signal_connect(button, "clicked", G_CALLBACK(open_app), g_object_get_data(G_OBJECT(button), "fg-key"));
    }
    GtkWidget *hint = gtk_label_new("Choose an app to mute it, keep it out of banners, or hide what its notifications say. "
                                    "The … button beside an app in the notification center does the same.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(group)), hint, FALSE, FALSE, 0);
}

static void apps_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    if (fg_settings_page == NOTIFICATIONS) fg_refresh_later();
}

void fg_notifications_page(GtkWidget *body, GSettings *desktop) {
    prefs = desktop;
    GSettingsSchema *schema = NULL;
    if (prefs) g_object_get(prefs, "settings-schema", &schema, NULL);
    per_app = schema && g_settings_schema_has_key(schema, "notification-apps") &&
              g_settings_schema_has_key(schema, "notification-sound");
    if (schema) g_settings_schema_unref(schema);
    fg_subpages(NOTIFICATIONS, open_sub);
    static gboolean watching;
    if (per_app && !watching) {
        watching = TRUE;
        g_signal_connect(prefs, "changed::notification-apps", G_CALLBACK(apps_changed), NULL);
        g_signal_connect(prefs, "changed::notification-sound", G_CALLBACK(apps_changed), NULL);
    }
    /* The search finds each app by its row in the list; its page's rows are the same for every app. */
    if (per_app && chosen_app && !fg_indexing()) {
        g_autoptr(FgNoteApp) app = fg_note_app_get(prefs, chosen_app);
        if (app) {
            app_page(body, app);
            return;
        }
        close_app(); /* removed meanwhile */
    }
    if (!watch_id) {
        GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (bus) {
            watch_id = g_dbus_connection_signal_subscribe(bus, NULL, "org.freedesktop.DBus.Properties",
                "PropertiesChanged", DUNST_PATH, DUNST_CMD, G_DBUS_SIGNAL_FLAGS_NONE, dunst_changed, NULL, NULL);
            g_object_unref(bus);
        }
    }
    GtkWidget *popups = fg_group(body, "Pop-ups");
    int paused = dunst_paused();
    GtkWidget *quiet = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(quiet), paused == 1);
    gtk_widget_set_sensitive(quiet, paused >= 0);
    g_signal_connect(quiet, "notify::active", G_CALLBACK(set_paused), NULL);
    fg_row(popups, "Do not disturb",
           paused >= 0 ? "Hold new pop-ups until you turn this off. Critical alerts are held too."
                       : "The notification service is not running.",
           quiet);
    GtkWidget *content = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(content), g_settings_get_boolean(prefs, "notification-content"));
    g_signal_connect(content, "notify::active", G_CALLBACK(set_content), NULL);
    fg_row(popups, "Show message text",
           "When off, pop-ups name only the app, so people near your screen cannot read messages.", content);
    if (per_app) {
        GtkWidget *sound = gtk_switch_new();
        g_settings_bind(prefs, "notification-sound", sound, "active", G_SETTINGS_BIND_DEFAULT);
        fg_row(popups, "Play sound", "A short alert when a notification arrives. Each app can be quiet on its own.",
               sound);
    }
    fg_row(popups, "Actions",
           "Click a pop-up to run its main action. Middle-click to choose another action.", NULL);
    banners(body);
    if (per_app) apps_group(body);
    history(body);
}
