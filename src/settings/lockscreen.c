/* Lock Screen: what stillo-lock shows while the session is locked, and when it locks. */
#include "settings.h"
#include <stdlib.h>

static void bound_switch(GtkWidget *group, GSettings *desktop, const char *key, const char *title,
                         const char *detail) {
    GtkWidget *toggle = gtk_switch_new();
    gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (schema && g_settings_schema_has_key(schema, key))
        g_settings_bind(desktop, key, toggle, "active", G_SETTINGS_BIND_DEFAULT);
    else
        gtk_widget_set_sensitive(toggle, FALSE);
    fg_row(group, title, detail, toggle);
}

static void content_sensitivity(GSettings *desktop, const char *key, gpointer row_switch) {
    (void)key;
    gtk_widget_set_sensitive(GTK_WIDGET(row_switch), g_settings_get_boolean(desktop, "lock-show-notifications"));
}

static void display_off_changed(GtkComboBox *combo, gpointer data) {
    const char *id = gtk_combo_box_get_active_id(combo);
    if (id) g_settings_set_int(G_SETTINGS(data), "lock-display-off", atoi(id));
}

static void display_off_row(GtkWidget *group, GSettings *desktop) {
    static const char *const choices[] = {"0", "Never", "30", "After 30 seconds", "60", "After 1 minute",
                                          "300", "After 5 minutes", "900", "After 15 minutes", "1800",
                                          "After 30 minutes", "3600", "After 1 hour", NULL};
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_widget_set_valign(combo, GTK_ALIGN_CENTER);
    for (int i = 0; choices[i] && choices[i + 1]; i += 2)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), choices[i], choices[i + 1]);
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (schema && g_settings_schema_has_key(schema, "lock-display-off")) {
        int seconds = g_settings_get_int(desktop, "lock-display-off");
        g_autofree char *id = g_strdup_printf("%d", seconds);
        if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), id)) {
            /* A value set elsewhere keeps its own entry. */
            g_autofree char *label = seconds % 60 ? g_strdup_printf("After %d seconds", seconds)
                                                  : g_strdup_printf("After %d minutes", seconds / 60);
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), id, label);
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), id);
        }
        g_signal_connect_object(combo, "changed", G_CALLBACK(display_off_changed), desktop, 0);
    } else {
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), "0");
        gtk_widget_set_sensitive(combo, FALSE);
    }
    fg_row(group, "Turn displays off",
           "How long the lock screen stays lit without a key press or mouse movement. Any key or movement "
           "turns the displays back on; that key is not typed into the password.", combo);
}

void fg_lock_screen_page(GtkWidget *body, GSettings *desktop) {
    GtkWidget *shown = fg_group(body, "While locked");
    bound_switch(shown, desktop, "lock-show-media", "Media controls",
                 "Show the song or video that is playing, with previous, play/pause and next.");
    bound_switch(shown, desktop, "lock-show-notifications", "Notifications",
                 "List notifications that arrive while the screen is locked.");
    GtkWidget *content = gtk_switch_new();
    gtk_widget_set_valign(content, GTK_ALIGN_CENTER);
    g_settings_bind(desktop, "lock-notification-content", content, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(shown, "Show notification text",
           "When off, locked notifications name only the app, so people near your screen cannot read them.",
           content);
    content_sensitivity(desktop, NULL, content);
    g_signal_connect_object(desktop, "changed::lock-show-notifications", G_CALLBACK(content_sensitivity), content, 0);
    fg_row(shown, "Battery and network", "Shown at the top right, as in the top bar.", NULL);

    display_off_row(shown, desktop);

    GtkWidget *when = fg_group(body, "Locking");
    bound_switch(when, desktop, "lock-on-suspend", "Lock before suspend",
                 "Lock the screen before the computer goes to sleep.");
    fg_row(when, "Lock now", "Press Super+L, or choose Lock screen in the top bar's session menu. "
           "Change the shortcut in Keyboard.", NULL);
}
