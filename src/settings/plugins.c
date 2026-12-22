#include "settings.h"
#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

/* Settings > Plugins: every installed plugin with its icon, language, what it adds and whether it runs,
 * and a page per plugin with its own settings (the manifest's [Setting <key>] groups), its shortcuts and
 * what went wrong. Everything comes from the plugin host over D-Bus (org.stillo.Plugins1); a setting is
 * written to the plugin's key file, which the helper libraries watch. */

#define SERVICE "org.stillo.Plugins"
#define OBJECT "/org/stillo/Plugins"
#define API "org.stillo.Plugins1"
#define GUIDE_DIR STILLO_DATA_DIR "/../doc/stillo"

static GDBusConnection *bus;
static char *shown;      /* the plugin whose page is open, or NULL for the list */
static guint save_timer; /* a text setting is saved shortly after typing stops */

typedef struct {
    char *id, *name, *description, *problem;
    gboolean enabled, running;
    GVariant *info; /* Describe() answer, or NULL on hosts that predate it */
} Plugin;

static void plugin_free(gpointer data) {
    Plugin *p = data;
    g_free(p->id); g_free(p->name); g_free(p->description); g_free(p->problem);
    if (p->info) g_variant_unref(p->info);
    g_free(p);
}

static const char *info_string(const Plugin *p, const char *key) {
    const char *value = NULL;
    if (p->info) g_variant_lookup(p->info, key, "&s", &value);
    return value ? value : "";
}

static void list_changed(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                         const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface;
    (void)signal; (void)parameters; (void)data;
    if (fg_settings_page == PLUGINS && !save_timer) fg_refresh_later();
}

static void call_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) g_variant_unref(reply);
    if (error) {
        fg_error(error->message);
        g_error_free(error);
        if (fg_settings_page == PLUGINS) fg_refresh_later();
    }
}

static gboolean toggle(GtkSwitch *widget, gboolean value, gpointer data) {
    (void)widget;
    g_dbus_connection_call(bus, SERVICE, OBJECT, API, "SetEnabled", g_variant_new("(sb)", (char *)data, value),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, call_done, NULL);
    return FALSE;
}

static void retry(GtkButton *button, gpointer data) {
    (void)button;
    g_dbus_connection_call(bus, SERVICE, OBJECT, API, "Retry", g_variant_new("(s)", (char *)data),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, call_done, NULL);
}

/* Problems the host reported, keyed by plugin ID or manifest path. Hosts older than the Diagnostics
 * method simply return nothing here. */
static GHashTable *read_diagnostics(GPtrArray **unowned) {
    GHashTable *by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    *unowned = g_ptr_array_new_with_free_func(g_free);
    GVariant *reply = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "Diagnostics", NULL,
        G_VARIANT_TYPE("(a(sss))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL);
    if (!reply) return by_id;
    GVariantIter *iter;
    const char *subject, *severity, *message;
    g_variant_get(reply, "(a(sss))", &iter);
    while (g_variant_iter_next(iter, "(&s&s&s)", &subject, &severity, &message)) {
        if (g_str_has_suffix(subject, ".plugin")) {
            if (!g_str_equal(severity, "info")) {
                g_autofree char *base = g_path_get_basename(subject);
                g_ptr_array_add(*unowned, g_strdup_printf("%s\n%s", base, message));
            }
            continue;
        }
        const char *old = g_hash_table_lookup(by_id, subject);
        g_hash_table_replace(by_id, g_strdup(subject), old ? g_strdup_printf("%s %s", old, message) : g_strdup(message));
    }
    g_variant_iter_free(iter);
    g_variant_unref(reply);
    return by_id;
}

static gint by_name(gconstpointer a, gconstpointer b) {
    const Plugin *x = *(Plugin *const *)a, *y = *(Plugin *const *)b;
    g_autofree char *left = g_utf8_casefold(x->name, -1), *right = g_utf8_casefold(y->name, -1);
    return g_utf8_collate(left, right);
}

/* The installed plugins, sorted by name, or NULL when the host is not running. */
static GPtrArray *read_plugins(GPtrArray **unowned) {
    GVariant *reply = bus ? g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "List", NULL,
        G_VARIANT_TYPE("(a(sssbb))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL) : NULL;
    *unowned = NULL;
    if (!reply) return NULL;
    g_autoptr(GHashTable) problems = read_diagnostics(unowned);
    GPtrArray *list = g_ptr_array_new_with_free_func(plugin_free);
    GVariantIter *iter;
    const char *id, *name, *description;
    gboolean enabled, running;
    g_variant_get(reply, "(a(sssbb))", &iter);
    while (g_variant_iter_next(iter, "(&s&s&sbb)", &id, &name, &description, &enabled, &running)) {
        Plugin *p = g_new0(Plugin, 1);
        p->id = g_strdup(id); p->name = g_strdup(name); p->description = g_strdup(description);
        p->enabled = enabled; p->running = running;
        p->problem = g_strdup(g_hash_table_lookup(problems, id));
        GVariant *info = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "Describe", g_variant_new("(s)", id),
            G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL);
        if (info) {
            p->info = g_variant_get_child_value(info, 0);
            g_variant_unref(info);
        }
        g_ptr_array_add(list, p);
    }
    g_variant_iter_free(iter);
    g_variant_unref(reply);
    g_ptr_array_sort(list, by_name);
    return list;
}

/* ---- What a plugin is: its tile, language and contributions ---- */

static const char *tint_for(const Plugin *p) {
    if (!p->enabled) return NULL;
    const char *runtime = info_string(p, "runtime");
    if (g_str_equal(runtime, "Python")) return "blue";
    if (g_str_equal(runtime, "JavaScript")) return "orange";
    if (g_str_equal(runtime, "C")) return "graphite";
    return "purple";
}

static GtkWidget *plugin_tile(const Plugin *p) {
    const char *icon = info_string(p, "icon");
    if (!*icon || !gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), icon)) icon = "application-x-addon-symbolic";
    return fg_tile(icon, tint_for(p));
}

/* "Search · Quick settings · Shortcuts", from Provides= and the manifest's other groups. */
static char *contributions(const Plugin *p) {
    GPtrArray *words = g_ptr_array_new();
    g_autofree const char **provides = NULL;
    if (p->info) g_variant_lookup(p->info, "provides", "^a&s", &provides);
    static const char *const names[][2] = {{"search", "Search results"}, {"quick-settings", "Quick settings"},
                                           {"shortcuts", "Shortcuts"}, {"top-bar", "Top bar item"},
                                           {"desktop-widgets", "Desktop widget"}};
    for (guint n = 0; n < G_N_ELEMENTS(names); n++)
        if (provides && g_strv_contains(provides, names[n][0])) g_ptr_array_add(words, (gpointer)names[n][1]);
    g_ptr_array_add(words, NULL);
    char *text = g_strjoinv(" · ", (char **)words->pdata);
    g_ptr_array_unref(words);
    return text;
}

static const char *state_text(const Plugin *p) {
    if (!p->enabled) return "Off";
    if (p->running) return "Running";
    return "Stopped";
}

/* ---- The list ---- */

static void open_plugin(GtkButton *button, gpointer data) {
    (void)button;
    g_free(shown);
    shown = g_strdup(data);
    fg_rebuild();
}

static void close_plugin(void) {
    g_clear_pointer(&shown, g_free);
}

static void open_uri(GtkButton *button, gpointer data) {
    (void)button;
    GError *error = NULL;
    if (!gtk_show_uri_on_window(fg_settings_window, data, GDK_CURRENT_TIME, &error)) {
        fg_error(error->message);
        g_error_free(error);
    }
}

static GtkWidget *link_button(const char *label, const char *uri) {
    GtkWidget *button = gtk_button_new_with_label(label);
    g_object_set_data_full(G_OBJECT(button), "uri", g_strdup(uri), g_free);
    g_signal_connect(button, "clicked", G_CALLBACK(open_uri), g_object_get_data(G_OBJECT(button), "uri"));
    return button;
}

static GtkWidget *plugin_switch(const Plugin *p) {
    GtkWidget *control = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(control), p->enabled);
    g_object_set_data_full(G_OBJECT(control), "plugin", g_strdup(p->id), g_free);
    g_signal_connect(control, "state-set", G_CALLBACK(toggle), g_object_get_data(G_OBJECT(control), "plugin"));
    g_autofree char *spoken = g_strdup_printf("Turn %s on or off", p->name);
    atk_object_set_name(gtk_widget_get_accessible(control), spoken);
    return control;
}

/* ---- Instant search over the installed plugins ---- */

static char *query;          /* kept across rebuilds, such as when a plugin starts or stops */
static gboolean query_focus; /* whether the search field had the keyboard when the page was rebuilt */

/* Everything a person might type to find a plugin: its name, what it does, its language, its ID, what it
 * adds and the names of its settings. Casefolded. */
static char *haystack(const Plugin *p) {
    GString *text = g_string_new(NULL);
    g_autofree char *adds = contributions(p);
    g_string_append_printf(text, "%s\n%s\n%s\n%s\n%s\n%s", p->name, p->description, info_string(p, "runtime"), p->id,
                           adds, state_text(p));
    g_autoptr(GVariant) settings = p->info ? g_variant_lookup_value(p->info, "settings", G_VARIANT_TYPE("aa{sv}")) : NULL;
    for (gsize n = 0; settings && n < g_variant_n_children(settings); n++) {
        g_autoptr(GVariant) setting = g_variant_get_child_value(settings, n);
        const char *name;
        if (g_variant_lookup(setting, "name", "&s", &name)) g_string_append_printf(text, "\n%s", name);
    }
    char *folded = g_utf8_casefold(text->str, -1);
    g_string_free(text, TRUE);
    return folded;
}

/* Whether a word of the text starts with the typed word: "top" finds "top bar" but not "Stop". */
static gboolean starts_a_word(const char *hay, const char *word) {
    for (const char *at = strstr(hay, word); at; at = strstr(at + 1, word)) {
        if (at == hay) return TRUE;
        gunichar before = g_utf8_get_char(g_utf8_find_prev_char(hay, at));
        if (!g_unichar_isalnum(before)) return TRUE;
    }
    return FALSE;
}

static gboolean matches(const char *hay, char **words) {
    for (guint n = 0; words[n]; n++)
        if (*words[n] && !starts_a_word(hay, words[n])) return FALSE;
    return TRUE;
}

/* Shows the rows that match every word, and the separators between the rows still shown. */
static void filter_rows(GtkWidget *card) {
    g_autofree char *folded = g_utf8_casefold(query ? query : "", -1);
    g_auto(GStrv) words = g_strsplit_set(g_strstrip(folded), " \t", -1);
    GList *children = gtk_container_get_children(GTK_CONTAINER(card));
    GtkWidget *empty = NULL;
    guint shown_rows = 0;
    for (GList *c = children; c; c = c->next) {
        const char *hay = g_object_get_data(c->data, "plugin-haystack");
        if (g_object_get_data(c->data, "plugin-empty")) empty = c->data;
        else if (hay) {
            gboolean visible = matches(hay, words);
            gtk_widget_set_visible(c->data, visible);
            shown_rows += visible;
        }
    }
    gboolean before = FALSE;
    for (GList *c = children; c; c = c->next) {
        if (!GTK_IS_SEPARATOR(c->data)) {
            if (c->data != empty && gtk_widget_get_visible(c->data)) before = TRUE;
            continue;
        }
        gboolean after = FALSE;
        for (GList *d = c->next; d && !after; d = d->next)
            if (!GTK_IS_SEPARATOR(d->data) && d->data != empty && gtk_widget_get_visible(d->data)) after = TRUE;
        /* only the separator directly before the next shown row stays */
        gboolean next_is_row = c->next && !GTK_IS_SEPARATOR(c->next->data) && gtk_widget_get_visible(c->next->data);
        gtk_widget_set_visible(c->data, before && after && next_is_row);
    }
    g_list_free(children);
    if (empty) {
        GtkWidget *words_label = g_object_get_data(G_OBJECT(empty), "plugin-empty-label");
        g_autofree char *text = g_strdup_printf("No plugins match \u201c%s\u201d", query ? query : "");
        gtk_label_set_text(GTK_LABEL(words_label), text);
        gtk_widget_set_visible(empty, shown_rows == 0);
    }
}

static void search_changed(GtkSearchEntry *entry, gpointer card) {
    g_free(query);
    query = g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)));
    filter_rows(card);
}

static gboolean search_focus(GtkWidget *entry, GdkEvent *event, gpointer data) {
    (void)entry; (void)data;
    query_focus = event->focus_change.in;
    return FALSE;
}

/* Escape empties the field; Enter or Down opens or moves to the first plugin still shown. */
static gboolean search_key(GtkWidget *entry, GdkEventKey *event, gpointer card) {
    if (event->keyval == GDK_KEY_Escape && *gtk_entry_get_text(GTK_ENTRY(entry))) {
        gtk_entry_set_text(GTK_ENTRY(entry), "");
        return TRUE;
    }
    gboolean enter = event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter;
    if (!enter && event->keyval != GDK_KEY_Down) return FALSE;
    GList *children = gtk_container_get_children(GTK_CONTAINER(card));
    GtkWidget *first = NULL;
    for (GList *c = children; c && !first; c = c->next)
        if (g_object_get_data(c->data, "plugin-haystack") && gtk_widget_get_visible(c->data))
            first = g_object_get_data(c->data, "plugin-button");
    g_list_free(children);
    if (!first) return FALSE;
    if (enter) gtk_button_clicked(GTK_BUTTON(first));
    else gtk_widget_grab_focus(first);
    return TRUE;
}

static GtkWidget *search_field(GtkWidget *body) {
    GtkWidget *entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Search plugins");
    atk_object_set_name(gtk_widget_get_accessible(entry), "Search plugins");
    gtk_widget_set_margin_top(entry, 4);
    gtk_box_pack_start(GTK_BOX(body), entry, FALSE, FALSE, 0);
    return entry;
}

static void list_rows(GtkWidget *body, GPtrArray *plugins) {
    GtkWidget *entry = fg_indexing() ? NULL : search_field(body);
    GtkWidget *card = fg_group(body, "Installed plugins");
    for (guint n = 0; n < plugins->len; n++) {
        Plugin *p = g_ptr_array_index(plugins, n);
        GtkWidget *trailing = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_box_pack_start(GTK_BOX(trailing), plugin_switch(p), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(trailing), fg_chevron(), FALSE, FALSE, 0);
        const char *runtime = info_string(p, "runtime");
        g_autofree char *detail = p->enabled && !p->running
            ? g_strdup_printf("Stopped: %s", p->problem ? p->problem : "use Retry on its page.")
            : *runtime ? g_strdup_printf("%s · %s", runtime, p->description) : g_strdup(p->description);
        GtkWidget *button = fg_icon_row(card, plugin_tile(p), p->name, detail, trailing, TRUE);
        g_object_set_data_full(G_OBJECT(button), "plugin", g_strdup(p->id), g_free);
        g_signal_connect(button, "clicked", G_CALLBACK(open_plugin), g_object_get_data(G_OBJECT(button), "plugin"));
        GtkWidget *row = button; /* the card holds the row, which holds the button and the switch */
        while (gtk_widget_get_parent(row) && gtk_widget_get_parent(row) != card) row = gtk_widget_get_parent(row);
        g_object_set_data_full(G_OBJECT(row), "plugin-haystack", haystack(p), g_free);
        g_object_set_data(G_OBJECT(row), "plugin-button", button);
    }
    if (!entry) return;
    GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(empty), "fg-row");
    GtkWidget *title = gtk_label_new(NULL), *hint = gtk_label_new("Try its name, what it does or the language it is written in.");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(title), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-detail");
    gtk_box_pack_start(GTK_BOX(empty), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(empty), hint, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(empty), "plugin-empty", GINT_TO_POINTER(1));
    g_object_set_data(G_OBJECT(empty), "plugin-empty-label", title);
    gtk_box_pack_start(GTK_BOX(card), empty, FALSE, FALSE, 0);
    /* The page shows everything at once afterwards; from here on the filter decides what is visible. */
    gtk_widget_show_all(card);
    gtk_widget_set_no_show_all(card, TRUE);
    if (query) gtk_entry_set_text(GTK_ENTRY(entry), query);
    filter_rows(card);
    g_signal_connect(entry, "search-changed", G_CALLBACK(search_changed), card);
    g_signal_connect(entry, "key-press-event", G_CALLBACK(search_key), card);
    g_signal_connect(entry, "focus-in-event", G_CALLBACK(search_focus), NULL);
    g_signal_connect(entry, "focus-out-event", G_CALLBACK(search_focus), NULL);
    if (query_focus || (query && *query)) {
        gtk_widget_grab_focus(entry);
        gtk_editable_set_position(GTK_EDITABLE(entry), -1);
    }
}

static void guide_rows(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Make your own");
    g_autofree char *guide = g_build_filename(GUIDE_DIR, "PLUGINS.md", NULL);
    g_autofree char *canonical = g_canonicalize_filename(guide, NULL);
    g_autofree char *guide_uri = g_filename_to_uri(canonical, NULL, NULL);
    fg_icon_row(card, fg_tile("help-browser-symbolic", "teal"), "Plugin guide",
                "Write plugins in Python, JavaScript, C or any language that speaks D-Bus. Seven examples show how.",
                guide_uri && g_file_test(canonical, G_FILE_TEST_EXISTS) ? link_button("Open", guide_uri) : NULL, FALSE);
    g_autofree char *folder = g_build_filename(g_get_user_data_dir(), "stillo", "plugins", NULL);
    g_mkdir_with_parents(folder, 0700);
    g_autofree char *folder_uri = g_filename_to_uri(folder, NULL, NULL);
    g_autofree char *home = g_strconcat("~", folder + strlen(g_get_home_dir()), NULL);
    fg_icon_row(card, fg_tile("folder-symbolic", "blue"), "Your plugin folder",
                g_str_has_prefix(folder, g_get_home_dir()) ? home : folder,
                folder_uri ? link_button("Show", folder_uri) : NULL, FALSE);
}

/* ---- One plugin's page ---- */

static char *setting_value(const char *file, const char *key, const char *fallback) {
    g_autoptr(GKeyFile) keys = g_key_file_new();
    char *value = g_key_file_load_from_file(keys, file, G_KEY_FILE_NONE, NULL)
                      ? g_key_file_get_string(keys, "Settings", key, NULL) : NULL;
    return value ? value : g_strdup(fallback);
}

static void save_setting(const char *file, const char *key, const char *value) {
    g_autoptr(GKeyFile) keys = g_key_file_new();
    g_key_file_load_from_file(keys, file, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_key_file_set_string(keys, "Settings", key, value);
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    GError *error = NULL;
    if (!g_key_file_save_to_file(keys, file, &error)) {
        fg_error(error->message);
        g_error_free(error);
    }
}

typedef struct {
    char *file, *key;
} Binding;

static void binding_free(gpointer data, GClosure *closure) {
    (void)closure;
    Binding *b = data;
    g_free(b->file); g_free(b->key); g_free(b);
}

static void binding_destroy(gpointer data) {
    binding_free(data, NULL);
}

static Binding *binding(const char *file, const char *key) {
    Binding *b = g_new0(Binding, 1);
    b->file = g_strdup(file); b->key = g_strdup(key);
    return b;
}

static gboolean switch_set(GtkSwitch *widget, gboolean value, Binding *b) {
    (void)widget;
    save_setting(b->file, b->key, value ? "true" : "false");
    return FALSE;
}

static void choice_set(GtkComboBox *combo, Binding *b) {
    const char *id = gtk_combo_box_get_active_id(combo);
    if (id) save_setting(b->file, b->key, id);
}

static void number_set(GtkSpinButton *spin, Binding *b) {
    double value = gtk_spin_button_get_value(spin);
    g_autofree char *text = gtk_spin_button_get_digits(spin) ? g_strdup_printf("%g", value)
                                                             : g_strdup_printf("%.0f", value);
    save_setting(b->file, b->key, text);
}

static gboolean text_save_now(gpointer data) {
    GtkEntry *entry = data;
    save_timer = 0;
    Binding *b = g_object_get_data(G_OBJECT(entry), "binding");
    save_setting(b->file, b->key, gtk_entry_get_text(entry));
    g_object_unref(entry);
    return G_SOURCE_REMOVE;
}

static void text_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    if (save_timer) {
        g_source_remove(save_timer);
        g_object_unref(editable);
    }
    save_timer = g_timeout_add(700, text_save_now, g_object_ref(editable));
}

static void text_done(GtkEntry *entry, gpointer data) {
    (void)data;
    if (!save_timer) return;
    g_source_remove(save_timer);
    text_save_now(entry);
}

static gboolean text_left(GtkWidget *entry, GdkEvent *event, gpointer data) {
    (void)event;
    text_done(GTK_ENTRY(entry), data);
    return FALSE;
}

static GtkWidget *setting_control(GVariant *setting, const char *file, const char *name) {
    const char *key, *type, *fallback, *unit = NULL;
    g_variant_lookup(setting, "key", "&s", &key);
    g_variant_lookup(setting, "type", "&s", &type);
    g_variant_lookup(setting, "default", "&s", &fallback);
    g_variant_lookup(setting, "unit", "&s", &unit);
    g_autofree char *value = setting_value(file, key, fallback);
    GtkWidget *control;
    if (g_str_equal(type, "boolean")) {
        control = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(control), g_ascii_strcasecmp(value, "true") == 0 || g_str_equal(value, "1"));
        g_signal_connect_data(control, "state-set", G_CALLBACK(switch_set), binding(file, key), binding_free, 0);
    } else if (g_str_equal(type, "choice")) {
        control = gtk_combo_box_text_new();
        g_autoptr(GVariant) choices = g_variant_lookup_value(setting, "choices", G_VARIANT_TYPE("a(ss)"));
        GVariantIter iter;
        const char *id, *label;
        if (choices) {
            g_variant_iter_init(&iter, choices);
            while (g_variant_iter_next(&iter, "(&s&s)", &id, &label))
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(control), id, label);
        }
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(control), value);
        g_signal_connect_data(control, "changed", G_CALLBACK(choice_set), binding(file, key), binding_free, 0);
    } else if (g_str_equal(type, "number")) {
        double min = 0, max = 1000000, step = 1;
        g_variant_lookup(setting, "min", "d", &min);
        g_variant_lookup(setting, "max", "d", &max);
        g_variant_lookup(setting, "step", "d", &step);
        GtkWidget *spin = gtk_spin_button_new_with_range(min, max, step > 0 ? step : 1);
        gboolean whole = step == (double)(long)step && min == (double)(long)min;
        gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), whole ? 0 : 2);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), g_ascii_strtod(value, NULL));
        g_signal_connect_data(spin, "value-changed", G_CALLBACK(number_set), binding(file, key), binding_free, 0);
        atk_object_set_name(gtk_widget_get_accessible(spin), name);
        control = spin;
        if (unit) {
            control = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_box_pack_start(GTK_BOX(control), spin, FALSE, FALSE, 0);
            GtkWidget *words = gtk_label_new(unit);
            gtk_style_context_add_class(gtk_widget_get_style_context(words), "fg-detail");
            gtk_box_pack_start(GTK_BOX(control), words, FALSE, FALSE, 0);
        }
    } else {
        control = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(control), value);
        const char *placeholder = NULL;
        if (g_variant_lookup(setting, "placeholder", "&s", &placeholder))
            gtk_entry_set_placeholder_text(GTK_ENTRY(control), placeholder);
        gtk_entry_set_width_chars(GTK_ENTRY(control), 22);
        g_object_set_data_full(G_OBJECT(control), "binding", binding(file, key), binding_destroy);
        g_signal_connect(control, "changed", G_CALLBACK(text_changed), NULL);
        g_signal_connect(control, "activate", G_CALLBACK(text_done), NULL);
        g_signal_connect(control, "focus-out-event", G_CALLBACK(text_left), NULL);
    }
    return control;
}

/* ---- A text setting with List=true: one row per word, each with a remove button, and a box to add one ----
 *
 * The value stays a line of words separated by spaces, so desktops that predate the list show the same value in
 * a text box. The names shown for the words are kept beside it, in [Labels]. When the plugin is on and its
 * manifest has Check=, what is typed goes to the plugin's program first, which answers with the words to add
 * ("value<Tab>name" lines) or with a sentence saying what is wrong and a failing status. */

typedef struct {
    char *file, *key, *fallback, *directory;
    char **check;          /* the program and its arguments, or NULL to add what is typed as it is */
    char *icon, *tint;
    GtkWidget *rows, *entry, *add, *spinner, *message, *choices;
    GCancellable *cancel;  /* cancelled when the page goes away */
} ListEditor;

static void list_fill(ListEditor *l);

static void list_free(gpointer data) {
    ListEditor *l = data;
    g_cancellable_cancel(l->cancel);
    g_object_unref(l->cancel);
    g_free(l->file); g_free(l->key); g_free(l->fallback); g_free(l->directory);
    g_free(l->icon); g_free(l->tint);
    g_strfreev(l->check);
    g_free(l);
}

static char **list_words(ListEditor *l) {
    g_autofree char *value = setting_value(l->file, l->key, l->fallback);
    g_auto(GStrv) parts = g_strsplit_set(value, " \t\r\n", -1);
    GPtrArray *words = g_ptr_array_new();
    for (guint n = 0; parts[n]; n++)
        if (*parts[n]) g_ptr_array_add(words, g_strdup(parts[n]));
    g_ptr_array_add(words, NULL);
    return (char **)g_ptr_array_free(words, FALSE);
}

/* [Labels] <key>: value;name;value;name. */
static char *list_label(ListEditor *l, const char *word) {
    g_autoptr(GKeyFile) keys = g_key_file_new();
    if (!g_key_file_load_from_file(keys, l->file, G_KEY_FILE_NONE, NULL)) return NULL;
    g_auto(GStrv) pairs = g_key_file_get_string_list(keys, "Labels", l->key, NULL, NULL);
    for (guint n = 0; pairs && pairs[n] && pairs[n + 1]; n += 2)
        if (g_str_equal(pairs[n], word) && *pairs[n + 1]) return g_strdup(pairs[n + 1]);
    return NULL;
}

/* Adds word (with its name, or NULL) or removes it, in one write so that the plugin sees one change. */
static void list_change(ListEditor *l, const char *word, const char *name, gboolean add) {
    g_auto(GStrv) words = list_words(l);
    g_autoptr(GKeyFile) keys = g_key_file_new();
    g_key_file_load_from_file(keys, l->file, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_auto(GStrv) old = g_key_file_get_string_list(keys, "Labels", l->key, NULL, NULL);
    g_autoptr(GString) value = g_string_new(NULL);
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    for (guint n = 0; words[n]; n++)
        if (!g_str_equal(words[n], word)) g_string_append_printf(value, "%s%s", value->len ? " " : "", words[n]);
    for (guint n = 0; old && old[n] && old[n + 1]; n += 2) {
        if (g_str_equal(old[n], word)) continue;
        g_ptr_array_add(labels, old[n]);
        g_ptr_array_add(labels, old[n + 1]);
    }
    if (add) {
        g_string_append_printf(value, "%s%s", value->len ? " " : "", word);
        if (name && *name) {
            g_ptr_array_add(labels, (char *)word);
            g_ptr_array_add(labels, (char *)name);
        }
    }
    g_key_file_set_string(keys, "Settings", l->key, value->str);
    if (labels->len)
        g_key_file_set_string_list(keys, "Labels", l->key, (const char *const *)labels->pdata, labels->len);
    else g_key_file_remove_key(keys, "Labels", l->key, NULL);
    g_autofree char *dir = g_path_get_dirname(l->file);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(keys, l->file, &error)) fg_error(error->message);
    list_fill(l);
}

/* Scrolls the page just far enough to show the end of the card, once it has its new size. */
static gboolean list_reveal(gpointer data) {
    GtkWidget *line = data, *view = gtk_widget_get_ancestor(line, GTK_TYPE_SCROLLED_WINDOW);
    GtkWidget *inside = view ? gtk_bin_get_child(GTK_BIN(view)) : NULL;
    if (GTK_IS_VIEWPORT(inside)) inside = gtk_bin_get_child(GTK_BIN(inside));
    GtkWidget *card = gtk_widget_get_parent(line);
    int y = 0;
    if (inside && card && gtk_widget_translate_coordinates(card, inside, 0, 0, NULL, &y))
        gtk_adjustment_clamp_page(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view)), y,
                                  y + gtk_widget_get_allocated_height(card) + 12);
    return G_SOURCE_REMOVE;
}

static void list_say(ListEditor *l, const char *text, gboolean wrong) {
    GtkStyleContext *style = gtk_widget_get_style_context(l->message);
    if (wrong) gtk_style_context_add_class(style, "fg-error");
    else gtk_style_context_remove_class(style, "fg-error");
    gtk_label_set_text(GTK_LABEL(l->message), text ? text : "");
    gtk_widget_set_visible(l->message, text && *text);
    if (text && *text)
        g_timeout_add_full(G_PRIORITY_LOW, 150, list_reveal, g_object_ref(l->message), g_object_unref);
}

static void list_clear_choices(ListEditor *l) {
    gtk_container_foreach(GTK_CONTAINER(l->choices), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    gtk_widget_hide(l->choices);
}

static gboolean list_has(ListEditor *l, const char *word) {
    g_auto(GStrv) words = list_words(l);
    return g_strv_contains((const char *const *)words, word);
}

static void list_remove(GtkButton *button, ListEditor *l) {
    g_autofree char *word = g_strdup(g_object_get_data(G_OBJECT(button), "word"));
    list_say(l, NULL, FALSE);
    list_change(l, word, NULL, FALSE); /* destroys the button */
}

static void list_choose(GtkButton *button, ListEditor *l) {
    list_change(l, g_object_get_data(G_OBJECT(button), "word"), g_object_get_data(G_OBJECT(button), "name"), TRUE);
    gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
    gtk_button_set_label(button, "Added");
}

/* An address without the part everyone knows, for a row's detail. */
static const char *short_word(const char *word) {
    if (g_str_has_prefix(word, "https://")) return word + strlen("https://");
    if (g_str_has_prefix(word, "http://")) return word + strlen("http://");
    return word;
}

static void ellipsize(GtkWidget *widget, gpointer data) {
    (void)data;
    if (GTK_IS_LABEL(widget)) {
        gtk_label_set_line_wrap(GTK_LABEL(widget), FALSE);
        gtk_label_set_ellipsize(GTK_LABEL(widget), PANGO_ELLIPSIZE_END);
    } else if (GTK_IS_CONTAINER(widget) && !GTK_IS_BUTTON(widget)) {
        gtk_container_foreach(GTK_CONTAINER(widget), ellipsize, NULL);
    }
}

static void list_row(ListEditor *l, GtkWidget *box, const char *word, const char *name, GtkWidget *button) {
    const char *address = short_word(word);
    g_autofree char *host = g_strndup(address, strcspn(address, "/"));
    const char *title = name && *name ? name : host;
    g_object_set_data_full(G_OBJECT(button), "word", g_strdup(word), g_free);
    g_object_set_data_full(G_OBJECT(button), "name", g_strdup(name), g_free);
    GtkWidget *row = fg_icon_row(box, fg_tile(l->icon, l->tint), title, g_str_equal(title, address) ? NULL : address,
                                 button, FALSE);
    ellipsize(row, NULL);
    gtk_widget_set_tooltip_text(row, word);
}

static void list_fill(ListEditor *l) {
    gtk_container_foreach(GTK_CONTAINER(l->rows), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    g_auto(GStrv) words = list_words(l);
    for (guint n = 0; words[n]; n++) {
        g_autofree char *name = list_label(l, words[n]);
        GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_BUTTON);
        gtk_style_context_add_class(gtk_widget_get_style_context(remove), "fg-round");
        gtk_widget_set_tooltip_text(remove, "Remove");
        g_signal_connect(remove, "clicked", G_CALLBACK(list_remove), l);
        list_row(l, l->rows, words[n], name, remove);
        g_autofree char *spoken = g_strdup_printf("Remove %s", name ? name : words[n]);
        atk_object_set_name(gtk_widget_get_accessible(remove), spoken);
    }
    if (words[0]) gtk_box_pack_start(GTK_BOX(l->rows), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    gtk_widget_show_all(l->rows);
}

static void list_busy(ListEditor *l, gboolean busy) {
    gtk_widget_set_sensitive(l->entry, !busy);
    gtk_widget_set_sensitive(l->add, !busy && *gtk_entry_get_text(GTK_ENTRY(l->entry)));
    gtk_widget_set_visible(l->spinner, busy);
    if (busy) gtk_spinner_start(GTK_SPINNER(l->spinner));
    else gtk_spinner_stop(GTK_SPINNER(l->spinner));
}

static void list_added(ListEditor *l, const char *word, const char *name) {
    if (list_has(l, word)) {
        list_say(l, "That one is already in the list.", FALSE);
        return;
    }
    list_change(l, word, name, TRUE);
    gtk_entry_set_text(GTK_ENTRY(l->entry), "");
}

static void list_checked(GObject *source, GAsyncResult *result, gpointer data) {
    g_autofree char *output = NULL;
    g_autoptr(GError) error = NULL;
    gboolean done = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &output, NULL, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) return; /* the page is gone, and l with it */
    ListEditor *l = data;
    list_busy(l, FALSE);
    if (done && !g_subprocess_get_successful(G_SUBPROCESS(source))) {
        g_autofree char *said = output ? g_strstrip(g_strdup(output)) : NULL;
        list_say(l, said && *said ? said : "The plugin could not check that.", TRUE);
        gtk_widget_grab_focus(l->entry);
        return;
    }
    g_auto(GStrv) lines = done && output ? g_strsplit(output, "\n", -1) : NULL;
    g_autoptr(GPtrArray) found = g_ptr_array_new(); /* value, name, value, name */
    for (guint n = 0; lines && lines[n]; n++) {
        char *tab = strchr(lines[n], '\t');
        if (tab) *tab = 0;
        if (!*lines[n] || strpbrk(lines[n], " \r")) continue;
        g_ptr_array_add(found, lines[n]);
        g_ptr_array_add(found, tab ? tab + 1 : (char *)"");
    }
    if (!found->len) {
        list_say(l, "The plugin could not check that.", TRUE);
    } else if (found->len == 2) {
        list_added(l, found->pdata[0], found->pdata[1]);
    } else {
        list_say(l, "There is more than one. Add the ones you want:", FALSE);
        for (guint n = 0; n < found->len; n += 2) {
            gboolean have = list_has(l, found->pdata[n]);
            GtkWidget *add = gtk_button_new_with_label(have ? "Added" : "Add");
            gtk_widget_set_sensitive(add, !have);
            g_signal_connect(add, "clicked", G_CALLBACK(list_choose), l);
            list_row(l, l->choices, found->pdata[n], found->pdata[n + 1], add);
        }
        gtk_widget_show_all(l->choices);
        gtk_entry_set_text(GTK_ENTRY(l->entry), "");
    }
    gtk_widget_grab_focus(l->entry);
}

static void list_add(GtkWidget *widget, ListEditor *l) {
    (void)widget;
    g_autofree char *typed = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(l->entry))));
    if (!*typed) return;
    list_say(l, NULL, FALSE);
    list_clear_choices(l);
    if (!l->check) {
        /* Several can be pasted at once. */
        g_auto(GStrv) words = g_strsplit_set(typed, " \t\r\n", -1);
        for (guint n = 0; words[n]; n++) {
            if (!*words[n]) continue;
            /* The default tells an address from another kind of word: "orf.at" becomes "https://orf.at". */
            gboolean address = g_str_has_prefix(l->fallback, "http") && !strstr(words[n], "://");
            g_autofree char *word = address ? g_strconcat("https://", words[n], NULL) : g_strdup(words[n]);
            list_added(l, word, NULL);
        }
        gtk_widget_grab_focus(l->entry);
        return;
    }
    g_autoptr(GPtrArray) command = g_ptr_array_new();
    for (guint n = 0; l->check[n]; n++) g_ptr_array_add(command, l->check[n]);
    g_ptr_array_add(command, typed);
    g_ptr_array_add(command, NULL);
    g_autoptr(GSubprocessLauncher) launch = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    if (*l->directory) g_subprocess_launcher_set_cwd(launch, l->directory);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_launcher_spawnv(launch, (const char *const *)command->pdata, &error);
    if (!child) {
        list_say(l, error->message, TRUE);
        return;
    }
    list_busy(l, TRUE);
    g_subprocess_communicate_utf8_async(child, NULL, l->cancel, list_checked, l);
}

static void list_typed(GtkEditable *editable, ListEditor *l) {
    (void)editable;
    gtk_widget_set_sensitive(l->add, *gtk_entry_get_text(GTK_ENTRY(l->entry)) != 0);
}

static void setting_list(GtkWidget *body, GVariant *setting, const char *file, const Plugin *p) {
    const char *key = "", *name = "", *description = "", *fallback = "", *placeholder = NULL;
    g_variant_lookup(setting, "key", "&s", &key);
    g_variant_lookup(setting, "name", "&s", &name);
    g_variant_lookup(setting, "description", "&s", &description);
    g_variant_lookup(setting, "default", "&s", &fallback);
    g_variant_lookup(setting, "placeholder", "&s", &placeholder);
    GtkWidget *card = fg_group(body, name);
    if (fg_indexing()) {
        fg_row(card, name, *description ? description : NULL, NULL);
        return;
    }
    ListEditor *l = g_new0(ListEditor, 1);
    l->file = g_strdup(file); l->key = g_strdup(key); l->fallback = g_strdup(fallback);
    l->directory = g_strdup(p ? info_string(p, "directory") : "");
    l->cancel = g_cancellable_new();
    /* A plugin that is off stays off: its program only runs here once the user has turned it on. */
    if (p && p->enabled) g_variant_lookup(setting, "check", "^as", &l->check);
    const char *icon = p ? info_string(p, "icon") : "";
    l->icon = g_strdup(*icon && gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), icon) ? icon
                                                                                            : "view-list-symbolic");
    l->tint = g_strdup(p ? tint_for(p) : NULL);
    g_object_set_data_full(G_OBJECT(card), "list-editor", l, list_free);

    l->rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(card), l->rows, FALSE, FALSE, 0);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    l->entry = gtk_entry_new();
    if (placeholder) gtk_entry_set_placeholder_text(GTK_ENTRY(l->entry), placeholder);
    g_autofree char *spoken = g_strdup_printf("Add to %s", name);
    atk_object_set_name(gtk_widget_get_accessible(l->entry), spoken);
    l->spinner = gtk_spinner_new();
    l->add = gtk_button_new_with_label("Add");
    gtk_widget_set_sensitive(l->add, FALSE);
    gtk_box_pack_start(GTK_BOX(line), l->entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(line), l->spinner, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), l->add, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), line, FALSE, FALSE, 0);
    l->message = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(l->message), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l->message), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l->message), "fg-list-message");
    gtk_box_pack_start(GTK_BOX(card), l->message, FALSE, FALSE, 0);
    l->choices = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(card), l->choices, FALSE, FALSE, 0);
    /* The page shows everything in it once it is built; these two show themselves when there is a reason. */
    gtk_widget_set_no_show_all(l->spinner, TRUE);
    gtk_widget_set_no_show_all(l->message, TRUE);
    g_signal_connect(l->entry, "changed", G_CALLBACK(list_typed), l);
    g_signal_connect(l->entry, "activate", G_CALLBACK(list_add), l);
    g_signal_connect(l->add, "clicked", G_CALLBACK(list_add), l);
    list_fill(l);
    if (*description) {
        GtkWidget *hint = gtk_label_new(description);
        gtk_label_set_xalign(GTK_LABEL(hint), 0);
        gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
        gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);
    }
}

static void reset_settings(GtkButton *button, gpointer data) {
    (void)button;
    if (g_remove(data) != 0 && errno != ENOENT) fg_error("The settings file could not be removed.");
    fg_rebuild();
}

/* The accelerator in effect: the user's override from Keyboard settings, else the plugin's suggestion. */
static char *effective_binding(const char *id, const char *action, const char *suggested) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop.keybindings", TRUE)
                                               : NULL;
    if (schema && g_settings_schema_has_key(schema, "plugin-shortcut-overrides")) {
        g_autoptr(GSettings) keys = g_settings_new("org.stillo.desktop.keybindings");
        g_autoptr(GVariant) overrides = g_settings_get_value(keys, "plugin-shortcut-overrides");
        g_autofree char *name = g_strdup_printf("%s/%s", id, action);
        const char *chosen;
        if (g_variant_lookup(overrides, name, "&s", &chosen)) return g_strdup(chosen);
    }
    return g_strdup(suggested);
}

static GtkWidget *key_caps(const char *accelerator) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    guint key = 0;
    GdkModifierType mods = 0;
    if (accelerator && *accelerator) gtk_accelerator_parse(accelerator, &key, &mods);
    if (!key) {
        GtkWidget *off = gtk_label_new("Off");
        gtk_style_context_add_class(gtk_widget_get_style_context(off), "fg-keys-off");
        gtk_box_pack_start(GTK_BOX(box), off, FALSE, FALSE, 0);
        return box;
    }
    g_autofree char *text = gtk_accelerator_get_label(key, mods);
    g_auto(GStrv) parts = g_strsplit(text, "+", -1);
    for (guint n = 0; parts[n]; n++) {
        if (!*parts[n]) continue;
        GtkWidget *cap = gtk_label_new(parts[n]);
        gtk_style_context_add_class(gtk_widget_get_style_context(cap), "fg-keycap");
        gtk_box_pack_start(GTK_BOX(box), cap, FALSE, FALSE, 0);
    }
    atk_object_set_name(gtk_widget_get_accessible(box), text);
    return box;
}

/* The manifest's [Setting] rows, in manifest order. A setting with a Group= goes in a titled group of that
 * name, made the first time the name comes up; the others share a group called Settings. Keys in skip are
 * left out (a page that shows them its own way). A list gets a card of its own. p is the plugin, or NULL when
 * the caller does not have it. Returns the card of the last row, or NULL when none shows. */
static GtkWidget *settings_groups(GtkWidget *body, GVariant *settings, const char *file, const char *const *skip,
                                  const Plugin *p) {
    if (!settings || !g_variant_n_children(settings) || !file || !*file) return NULL;
    g_autoptr(GHashTable) cards = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GtkWidget *last = NULL;
    for (gsize n = 0; n < g_variant_n_children(settings); n++) {
        g_autoptr(GVariant) setting = g_variant_get_child_value(settings, n);
        const char *key = "", *name = "", *description = "", *group = "Settings";
        g_variant_lookup(setting, "key", "&s", &key);
        if (skip && g_strv_contains(skip, key)) continue;
        g_variant_lookup(setting, "name", "&s", &name);
        g_variant_lookup(setting, "description", "&s", &description);
        g_variant_lookup(setting, "group", "&s", &group);
        gboolean list = FALSE;
        if (g_variant_lookup(setting, "list", "b", &list) && list) {
            setting_list(body, setting, file, p);
            continue;
        }
        GtkWidget *card = g_hash_table_lookup(cards, group);
        if (!card) {
            card = fg_group(body, group);
            g_hash_table_insert(cards, g_strdup(group), card);
        }
        fg_row(card, name, *description ? description : NULL, setting_control(setting, file, name));
        last = card;
    }
    return last;
}

gboolean fg_plugin_settings(GtkWidget *body, const char *id, const char *const *skip) {
    if (!bus) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GVariant *reply = bus ? g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "Describe", g_variant_new("(s)", id),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL) : NULL;
    if (!reply) return FALSE;
    g_autoptr(GVariant) info = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);
    g_autoptr(GVariant) settings = g_variant_lookup_value(info, "settings", G_VARIANT_TYPE("aa{sv}"));
    const char *file = "";
    g_variant_lookup(info, "settings-file", "&s", &file);
    return settings_groups(body, settings, file, skip, NULL) != NULL;
}

static void plugin_page(GtkWidget *body, const Plugin *p) {
    fg_detail_header(p->name, close_plugin);
    /* The plugin itself: its tile, name, what it does and the switch. */
    GtkWidget *card = fg_group(body, "Plugin");
    GtkWidget *tile = plugin_tile(p);
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-large");
    GList *inside = gtk_container_get_children(GTK_CONTAINER(tile));
    gtk_image_set_pixel_size(GTK_IMAGE(inside->data), 28);
    g_list_free(inside);
    fg_icon_row(card, tile, p->name, p->description, plugin_switch(p), FALSE);

    card = fg_group(body, "Status");
    GtkWidget *again = NULL;
    if (p->enabled && !p->running) {
        again = gtk_button_new_with_label("Retry");
        g_object_set_data_full(G_OBJECT(again), "plugin", g_strdup(p->id), g_free);
        g_signal_connect(again, "clicked", G_CALLBACK(retry), g_object_get_data(G_OBJECT(again), "plugin"));
    }
    fg_row(card, state_text(p), p->problem ? p->problem
                                : p->running ? "Its process is running and answering the desktop."
                                : p->enabled ? "It is turned on but not running."
                                             : "Turn it on to start it. Turning it off stops its process.", again);
    const char *runtime = info_string(p, "runtime");
    g_autofree char *adds = contributions(p);
    if (*runtime) fg_row(card, "Written in", NULL, gtk_label_new(runtime));
    if (*adds) {
        GtkWidget *words = gtk_label_new(adds);
        gtk_label_set_line_wrap(GTK_LABEL(words), TRUE);
        gtk_label_set_xalign(GTK_LABEL(words), 1);
        fg_row(card, "Adds", NULL, words);
    }

    g_autofree const char **provides = NULL;
    if (p->info) g_variant_lookup(p->info, "provides", "^a&s", &provides);
    if (provides && g_strv_contains(provides, "desktop-widgets")) {
        card = fg_group(body, "Widgets");
        if (g_strv_contains(provides, "top-bar"))
            fg_row(card, "Show in", "The top bar, the desktop behind your windows, or both.",
                   fg_widget_placement_control(p->id));
        GtkWidget *more = gtk_button_new_with_label("Widgets\u2026");
        g_object_set_data_full(G_OBJECT(more), "plugin", g_strdup(p->id), g_free);
        g_signal_connect(more, "clicked", G_CALLBACK(fg_widgets_open_for), g_object_get_data(G_OBJECT(more), "plugin"));
        fg_row(card, "Sizes and arrangement", "Choose each widget's size and where widgets line up.", more);
    }

    g_autoptr(GVariant) settings = p->info ? g_variant_lookup_value(p->info, "settings", G_VARIANT_TYPE("aa{sv}")) : NULL;
    const char *file = info_string(p, "settings-file");
    GtkWidget *last = settings_groups(body, settings, file, NULL, p);
    if (last && g_file_test(file, G_FILE_TEST_EXISTS)) {
        GtkWidget *reset = gtk_button_new_with_label("Reset");
        g_object_set_data_full(G_OBJECT(reset), "file", g_strdup(file), g_free);
        g_signal_connect(reset, "clicked", G_CALLBACK(reset_settings), g_object_get_data(G_OBJECT(reset), "file"));
        fg_row(last, "Restore the plugin's defaults", NULL, reset);
    }

    g_autoptr(GVariant) shortcuts = p->info ? g_variant_lookup_value(p->info, "shortcuts", G_VARIANT_TYPE("a(sss)")) : NULL;
    if (shortcuts && g_variant_n_children(shortcuts)) {
        card = fg_group(body, "Shortcuts");
        GVariantIter iter;
        const char *action, *name, *suggested;
        g_variant_iter_init(&iter, shortcuts);
        while (g_variant_iter_next(&iter, "(&s&s&s)", &action, &name, &suggested)) {
            g_autofree char *keys = effective_binding(p->id, action, suggested);
            fg_row(card, name, NULL, key_caps(keys));
            const char *const found[] = {keys, NULL};
            if (keys && *keys) fg_index_keys(found);
        }
        GtkWidget *hint = gtk_label_new("Built-in shortcuts win when the keys are already taken.");
        gtk_label_set_xalign(GTK_LABEL(hint), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
        gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);
    }

    const char *directory = info_string(p, "directory");
    if (*directory) {
        card = fg_group(body, "Installed in");
        g_autofree char *uri = g_filename_to_uri(directory, NULL, NULL);
        fg_row(card, directory, "Plugins run as you, with access to your files. Install them only from people you trust.",
               uri ? link_button("Show", uri) : NULL);
    }
}

/* ---- The page ---- */

void fg_plugins_select(const char *id) {
    g_free(shown);
    shown = g_strdup(id);
}

static void open_sub(const char *sub) {
    fg_plugins_select(sub);
}

void fg_plugins_page(GtkWidget *body, GSettings *desktop) {
    fg_subpages(PLUGINS, open_sub);
    if (!bus) {
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (bus) g_dbus_connection_signal_subscribe(bus, SERVICE, API, "Changed", OBJECT, NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, list_changed, NULL, NULL);
    }
    GPtrArray *unowned;
    g_autoptr(GPtrArray) plugins = read_plugins(&unowned);
    if (!plugins) {
        GtkWidget *group = fg_group(body, "Installed plugins");
        if (desktop) {
            GtkWidget *control = gtk_switch_new();
            g_settings_bind(desktop, "resource-monitor-enabled", control, "active", G_SETTINGS_BIND_DEFAULT);
            fg_row(group, "Resource Monitor", "Show system usage in the Stillo top bar.", control);
        } else fg_row(group, "Plugin preferences unavailable", "The desktop's plugin host is not running.", NULL);
        return;
    }
    if (fg_indexing()) { /* each plugin's settings are found by the settings search, on its own page */
        list_rows(body, plugins);
        for (guint n = 0; n < plugins->len; n++) {
            Plugin *p = g_ptr_array_index(plugins, n);
            fg_index_sub(p->id);
            plugin_page(body, p);
        }
        fg_index_sub(NULL);
        g_ptr_array_unref(unowned);
        return;
    }
    if (shown) {
        for (guint n = 0; n < plugins->len; n++) {
            Plugin *p = g_ptr_array_index(plugins, n);
            if (g_str_equal(p->id, shown)) {
                plugin_page(body, p);
                g_ptr_array_unref(unowned);
                return;
            }
        }
        close_plugin(); /* removed meanwhile */
    }
    GtkWidget *intro = gtk_label_new("Plugins add search results, quick settings, shortcuts, top-bar items and desktop widgets. "
                                     "Each runs as its own program, so a failing plugin cannot take the desktop down.");
    gtk_label_set_line_wrap(GTK_LABEL(intro), TRUE);
    gtk_label_set_xalign(GTK_LABEL(intro), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(intro), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), intro, FALSE, FALSE, 0);
    list_rows(body, plugins);
    if (unowned->len) {
        GtkWidget *skipped = fg_group(body, "Plugins that could not be loaded");
        for (guint n = 0; n < unowned->len; n++) {
            char **parts = g_strsplit(g_ptr_array_index(unowned, n), "\n", 2);
            fg_icon_row(skipped, fg_tile("dialog-warning-symbolic", "orange"), parts[0], parts[1], NULL, FALSE);
            g_strfreev(parts);
        }
    }
    g_ptr_array_unref(unowned);
    guide_rows(body);
}
