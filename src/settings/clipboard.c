#include "settings.h"
#include "../terminal/clipboard-provider.h"

static void save_command(GtkButton *button, GtkEntry *entry) {
    (void)button;
    GSettings *prefs = g_object_get_data(G_OBJECT(entry), "fg-prefs");
    const char *input = gtk_entry_get_text(entry);
    g_auto(GStrv) args = NULL;
    if (*input) {
        g_autoptr(GError) error = NULL;
        if (!g_shell_parse_argv(input, NULL, &args, &error)) {
            fg_error(error->message);
            return;
        }
        g_auto(GStrv) resolved = fg_history_resolve("custom", (const char *const *)args, NULL);
        if (!resolved) {
            fg_error("Choose an executable on PATH or enter its full path.");
            return;
        }
    }
    g_settings_set_strv(prefs, "clipboard-history-command", (const char *const *)args);
}

static void selected(GtkComboBox *box, GSettings *prefs) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_string(prefs, "clipboard-history-provider", id);
}

static void rebuild_on_change(GSettings *prefs, const char *key, GtkWidget *page) {
    (void)prefs; (void)key; (void)page;
    fg_refresh_later();
}

static void open_history(GtkButton *b, GSettings *prefs) {
    (void)b;
    fg_history_launch(fg_settings_window, prefs);
}

#ifndef STILLO_APP_PREFERENCES
static void bound_switch(GtkWidget *group, GSettings *prefs, const char *key, const char *title, const char *detail) {
    GtkWidget *toggle = gtk_switch_new();
    g_settings_bind(prefs, key, toggle, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(group, title, detail, toggle);
}

/* Hidden characters: the shell cleans copied text (src/shell/clipboard-guard.c); the options show while it is on. */
static void hidden_characters(GtkWidget *body, GSettings *prefs) {
    GSettingsSchema *schema = NULL;
    g_object_get(prefs, "settings-schema", &schema, NULL);
    gboolean known = schema && g_settings_schema_has_key(schema, "clipboard-clean-lookalikes");
    if (schema) g_settings_schema_unref(schema);
    if (!known) return;
    GtkWidget *group = fg_group(body, "Hidden Characters");
    GtkWidget *toggle = gtk_switch_new();
    g_settings_bind(prefs, "clipboard-clean", toggle, "active", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(toggle), "Remove hidden characters");
    fg_icon_row(group, fg_tile("edit-paste-symbolic", "orange"), "Remove hidden characters",
                "Cleans text when you copy it: zero-width characters, invisible tags and direction tricks that "
                "some AI tools and watermarks add. Images, files and other data stay as they are.",
                toggle, FALSE);
    if (g_settings_get_boolean(prefs, "clipboard-clean") || fg_indexing()) {
        bound_switch(group, prefs, "clipboard-clean-notice", "Show a notice",
                     "Says what was removed, with a button to use the original text instead.");
        bound_switch(group, prefs, "clipboard-clean-spaces", "Replace unusual spaces",
                     "Narrow, thin and other special spaces become normal spaces.");
        bound_switch(group, prefs, "clipboard-clean-nbsp", "Replace no-break spaces",
                     "Off keeps them, as French and careful German typography use them.");
        bound_switch(group, prefs, "clipboard-clean-keep-rtl", "Keep direction marks in right-to-left text",
                     "Hebrew, Arabic and Persian text needs them. Elsewhere they are always removed.");
        bound_switch(group, prefs, "clipboard-clean-lookalikes", "Replace lookalike letters",
                     "Cyrillic or Greek letters hidden in Latin words, such as a Cyrillic \u201ca\u201d in "
                     "\u201cpaypal\u201d, become Latin letters.");
    }
    g_signal_connect_object(prefs, "changed::clipboard-clean", G_CALLBACK(rebuild_on_change), group, 0);
}
#endif
void fg_clipboard_page(GtkWidget *body, GSettings *prefs) {
    if (!prefs) {
        fg_row(fg_group(body, "Terminal"), "Stillo preferences are unavailable", NULL, NULL);
        return;
    }
#ifdef STILLO_APP_PREFERENCES
    GtkWidget *group = fg_group(body, "Clipboard");
#else
    hidden_characters(body, prefs);
    GtkWidget *group = fg_group(body, "Terminal");
#endif
    GtkWidget *direct = gtk_switch_new();
    g_settings_bind(prefs, "terminal-right-click-paste", direct, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(group, "Paste on right-click", "When off, right-click opens the terminal menu.", direct);
    group = fg_group(body, "Clipboard history");
    g_autofree char *mode = g_settings_get_string(prefs, "clipboard-history-provider");
    g_auto(GStrv) custom = g_settings_get_strv(prefs, "clipboard-history-command");
    GtkWidget *providers = gtk_combo_box_text_new();
    GtkComboBoxText *choices = GTK_COMBO_BOX_TEXT(providers);
    gtk_combo_box_text_append(choices, "auto", "Automatic");
    gtk_combo_box_text_append(choices, "disabled", "Disabled");
    const char *managers[] = {"gpaste", "copyq"};
    for (guint i = 0; i < G_N_ELEMENTS(managers); ++i) {
        const char *name = NULL;
        g_auto(GStrv) argv = fg_history_resolve(managers[i], NULL, &name);
        if (argv) gtk_combo_box_text_append(choices, managers[i], name);
        else if (g_str_equal(mode, managers[i])) {
            g_autofree char *missing = g_strdup_printf("%s (unavailable)", g_str_equal(mode, "gpaste") ? "GPaste" : "CopyQ");
            gtk_combo_box_text_append(choices, managers[i], missing);
        }
    }
    gtk_combo_box_text_append(choices, "custom", "Custom command");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(choices), mode);
    g_signal_connect(choices, "changed", G_CALLBACK(selected), prefs);
    fg_row(group, "History provider", "Adds a history action beside Paste in Stillo Terminal.", providers);
    if (g_str_equal(mode, "custom")) {
        GString *text = g_string_new(NULL);
        for (guint i = 0; custom && custom[i]; ++i) {
            g_autofree char *quoted = g_shell_quote(custom[i]);
            if (i) g_string_append_c(text, ' ');
            g_string_append(text, quoted);
        }
        GtkWidget *editor = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        GtkWidget *entry = gtk_entry_new();
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Executable and arguments");
        atk_object_set_name(gtk_widget_get_accessible(entry), "History command");
        gtk_entry_set_text(GTK_ENTRY(entry), text->str);
        g_string_free(text, TRUE);
        g_object_set_data(G_OBJECT(entry), "fg-prefs", prefs);
        GtkWidget *save = gtk_button_new_with_label("Save");
        g_signal_connect(save, "clicked", G_CALLBACK(save_command), entry);
        g_signal_connect_swapped(entry, "activate", G_CALLBACK(gtk_button_clicked), save);
        gtk_box_pack_start(GTK_BOX(editor), entry, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(editor), save, FALSE, FALSE, 0);
        fg_row(group, "Command", "Quote arguments that contain spaces.", editor);
    }
    const char *name = NULL;
    g_auto(GStrv) argv = fg_history_resolve(mode, (const char *const *)custom, &name);
    if (argv) {
        GtkWidget *open = gtk_button_new_with_label("Open history");
        g_signal_connect(open, "clicked", G_CALLBACK(open_history), prefs);
        fg_row(group, "Selected provider", name, open);
    } else if (!g_str_equal(mode, "disabled")) {
        fg_row(group, "History unavailable",
               g_str_equal(mode, "custom") ? "Save a valid command to enable history."
                                          : "Install a clipboard manager or choose a custom command.", NULL);
    }
    g_signal_connect_object(prefs, "changed::clipboard-history-provider", G_CALLBACK(rebuild_on_change), group, 0);
    g_signal_connect_object(prefs, "changed::clipboard-history-command", G_CALLBACK(rebuild_on_change), group, 0);
}
