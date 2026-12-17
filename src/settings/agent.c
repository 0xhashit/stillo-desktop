/* Settings > Agent: model providers and sign-in, what still needs setting up, access rules, local commands,
 * the agent's own computer (FlintVM) and voice input. Shown only when the optional stillo-agent package is
 * installed. Providers, keys and status go through the agent's D-Bus interface org.stillo.Agent.Settings;
 * the rest are GSettings keys of org.stillo.agent. */
#include "settings.h"
#include <string.h>

#ifndef HAVE_JSON_GLIB
gboolean fg_agent_available(void) { return FALSE; }
void fg_agent_page(GtkWidget *body) { (void)body; }
#else
#include <json-glib/json-glib.h>

#define BUS_NAME "org.stillo.Agent"
#define BUS_PATH "/org/stillo/Agent"
#define BUS_IFACE "org.stillo.Agent.Settings"

static GSettings *agent_prefs, *desktop_prefs;
static JsonNode *status_node;       /* the last status from the agent */
static char *status_error;          /* why the agent could not be reached */
static gboolean status_pending;
static char *sub;                   /* the subpage shown: "provider:ID", "custom" or "vm" */
static JsonNode *doctor_node;       /* flint doctor's checks */
static gboolean doctor_running, signing_in;
static GtkWidget *voice_bar, *voice_label;
static guint changed_watch;

static GSettingsSchema *schema(const char *id) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    return src ? g_settings_schema_source_lookup(src, id, TRUE) : NULL;
}

gboolean fg_agent_available(void) {
    static int known = -1;
    if (known < 0) {
        g_autofree char *path = g_find_program_in_path("stillo-agent");
        GSettingsSchema *s = schema("org.stillo.agent");
        known = path && s;
        if (s) g_settings_schema_unref(s);
    }
    return known;
}

static GSettings *prefs(void) {
    if (!agent_prefs) agent_prefs = g_settings_new("org.stillo.agent");
    return agent_prefs;
}

/* ---- JSON helpers ---- */

static JsonObject *status(void) {
    return status_node && JSON_NODE_HOLDS_OBJECT(status_node) ? json_node_get_object(status_node) : NULL;
}
static JsonObject *obj(JsonObject *o, const char *k) {
    return o && json_object_has_member(o, k) && JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, k))
               ? json_object_get_object_member(o, k) : NULL;
}
static JsonArray *arr(JsonObject *o, const char *k) {
    return o && json_object_has_member(o, k) && JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, k))
               ? json_object_get_array_member(o, k) : NULL;
}
static const char *str(JsonObject *o, const char *k) {
    if (!o || !json_object_has_member(o, k)) return NULL;
    JsonNode *n = json_object_get_member(o, k);
    return JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL;
}
static gboolean flag(JsonObject *o, const char *k) {
    return o && json_object_has_member(o, k) && json_object_get_boolean_member_with_default(o, k, FALSE);
}
static gint64 num(JsonObject *o, const char *k) {
    return o && json_object_has_member(o, k) ? json_object_get_int_member_with_default(o, k, 0) : 0;
}

static JsonObject *provider(const char *id) {
    JsonArray *list = arr(obj(status(), "providers"), "providers");
    for (guint i = 0; list && i < json_array_get_length(list); i++) {
        JsonObject *p = json_array_get_object_element(list, i);
        if (g_strcmp0(str(p, "id"), id) == 0) return p;
    }
    return NULL;
}

/* ---- talking to the agent ---- */

typedef void (*Replied)(JsonObject *reply, const char *error, gpointer data);
typedef struct {
    Replied done;
    gpointer data;
} Call;

static void take_status(JsonNode *n) {
    g_clear_pointer(&status_node, json_node_unref);
    status_node = n;
}

static void called(GObject *source, GAsyncResult *result, gpointer data) {
    Call *c = data;
    GError *error = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    JsonObject *reply = NULL;
    if (v) {
        const char *text = NULL;
        g_variant_get(v, "(&s)", &text);
        JsonParser *parser = json_parser_new();
        if (json_parser_load_from_data(parser, text, -1, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
            take_status(json_node_copy(json_parser_get_root(parser)));
            reply = status();
            g_clear_pointer(&status_error, g_free);
        }
        g_object_unref(parser);
        g_variant_unref(v);
    } else {
        g_free(status_error);
        status_error = g_strdup(error->message);
    }
    if (c->done) c->done(reply, error ? error->message : NULL, c->data);
    g_clear_error(&error);
    g_free(c);
}

static void changed_signal(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *params, gpointer data);

static void call(JsonObject *request, int timeout_ms, Replied done, gpointer data) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    JsonNode *n = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(n, request);
    g_autofree char *text = json_to_string(n, FALSE);
    json_node_unref(n);
    Call *c = g_new0(Call, 1);
    c->done = done;
    c->data = data;
    if (!bus) {
        called(NULL, NULL, c);
        return;
    }
    if (!changed_watch)
        changed_watch = g_dbus_connection_signal_subscribe(bus, BUS_NAME, BUS_IFACE, "Changed", BUS_PATH, NULL,
                                                           G_DBUS_SIGNAL_FLAGS_NONE, changed_signal, NULL, NULL);
    g_dbus_connection_call(bus, BUS_NAME, BUS_PATH, BUS_IFACE, "Call", g_variant_new("(s)", text),
                           G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, called, c);
    g_object_unref(bus);
}

static JsonObject *request(const char *op) {
    JsonObject *o = json_object_new();
    json_object_set_string_member(o, "op", op);
    return o;
}

static void rebuild_on_reply(JsonObject *reply, const char *error, gpointer data) {
    (void)reply;
    (void)error;
    (void)data;
    status_pending = FALSE;
    if (fg_settings_page == AGENT) fg_rebuild();
}

static void message_on_reply(JsonObject *reply, const char *error, gpointer data) {
    (void)data;
    if (error) fg_error(error);
    else if (reply && json_object_has_member(reply, "ok") && !flag(reply, "ok") && str(reply, "message"))
        fg_error(str(reply, "message"));
    rebuild_on_reply(reply, error, NULL);
}

static void refresh(void) {
    if (status_pending) return;
    status_pending = TRUE;
    call(request("status"), 15000, rebuild_on_reply, NULL);
}

static gboolean refresh_once(gpointer data) {
    (void)data;
    refresh();
    return G_SOURCE_REMOVE;
}

static void changed_signal(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                           const char *signal, GVariant *params, gpointer data) {
    (void)bus, (void)sender, (void)path, (void)iface, (void)signal, (void)data;
    const char *text = NULL;
    g_variant_get(params, "(&s)", &text);
    JsonParser *parser = json_parser_new();
    if (json_parser_load_from_data(parser, text, -1, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
        JsonObject *e = json_node_get_object(json_parser_get_root(parser));
        if (g_strcmp0(str(e, "type"), "voice_install") == 0) {
            if (voice_bar && GTK_IS_PROGRESS_BAR(voice_bar))
                gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(voice_bar),
                                              json_object_get_double_member_with_default(e, "fraction", 0));
            if (voice_label && GTK_IS_LABEL(voice_label)) gtk_label_set_text(GTK_LABEL(voice_label), str(e, "status"));
            if (flag(e, "done")) {
                voice_bar = voice_label = NULL;
                refresh();
            }
        }
    }
    g_object_unref(parser);
}

/* ---- small controls ---- */

static void free_data(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static GtkWidget *bound_switch(GSettings *s, const char *key) {
    GtkWidget *w = gtk_switch_new();
    g_settings_bind(s, key, w, "active", G_SETTINGS_BIND_DEFAULT);
    return w;
}

static GtkWidget *bound_combo(const char *key, const char *const *ids, const char *const *labels) {
    GtkWidget *w = gtk_combo_box_text_new();
    for (int i = 0; ids[i]; i++) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(w), ids[i], labels[i]);
    g_settings_bind(prefs(), key, w, "active-id", G_SETTINGS_BIND_DEFAULT);
    return w;
}

static GtkWidget *bound_spin(const char *key, int min, int max, int step) {
    GtkWidget *w = gtk_spin_button_new_with_range(min, max, step);
    g_settings_bind(prefs(), key, w, "value", G_SETTINGS_BIND_DEFAULT);
    return w;
}

static GtkWidget *button(const char *text, GCallback cb, gpointer data, gboolean suggested) {
    GtkWidget *b = gtk_button_new_with_label(text);
    if (suggested) gtk_style_context_add_class(gtk_widget_get_style_context(b), "suggested-action");
    g_signal_connect(b, "clicked", cb, data);
    return b;
}

static void open_sub(const char *name) {
    g_free(sub);
    sub = g_strdup(name);
    fg_rebuild();
}
static void back(void) { open_sub(NULL); }
static void open_sub_clicked(GtkButton *b, gpointer name) { (void)b; open_sub(name); }

static void open_uri(GtkButton *b, gpointer uri) {
    (void)b;
    g_app_info_launch_default_for_uri(uri, NULL, NULL);
}

/* A list of strings in a GSettings key: one row per entry with Remove, and a row to add one. */
typedef struct {
    char *key;
    GtkWidget *entry;
} ListAdd;

static void list_remove(GtkButton *b, gpointer key) {
    const char *value = g_object_get_data(G_OBJECT(b), "value");
    g_auto(GStrv) list = g_settings_get_strv(prefs(), key);
    GPtrArray *keep = g_ptr_array_new();
    for (char **p = list; *p; p++) if (g_strcmp0(*p, value) != 0) g_ptr_array_add(keep, *p);
    g_ptr_array_add(keep, NULL);
    g_settings_set_strv(prefs(), key, (const char *const *)keep->pdata);
    g_ptr_array_free(keep, TRUE);
    fg_rebuild();
}

static void list_add(GtkWidget *w, gpointer data) {
    (void)w;
    ListAdd *a = data;
    g_autofree char *value = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(a->entry))));
    if (!*value) return;
    g_auto(GStrv) list = g_settings_get_strv(prefs(), a->key);
    if (g_strv_contains((const char *const *)list, value)) return;
    GStrvBuilder *b = g_strv_builder_new();
    g_strv_builder_addv(b, (const char **)list);
    g_strv_builder_add(b, value);
    g_auto(GStrv) next = g_strv_builder_end(b);
    g_strv_builder_unref(b);
    g_settings_set_strv(prefs(), a->key, (const char *const *)next);
    fg_rebuild();
}

static void list_add_free(gpointer data, GClosure *closure) {
    (void)closure;
    ListAdd *a = data;
    g_free(a->key);
    g_free(a);
}

static void list_editor(GtkWidget *group, const char *key, const char *add_title, const char *placeholder,
                        const char *empty) {
    g_auto(GStrv) list = g_settings_get_strv(prefs(), key);
    for (char **p = list; *p; p++) {
        GtkWidget *remove = gtk_button_new_with_label("Remove");
        g_object_set_data_full(G_OBJECT(remove), "value", g_strdup(*p), g_free);
        g_signal_connect(remove, "clicked", G_CALLBACK(list_remove), (gpointer)g_intern_string(key));
        fg_row(group, *p, NULL, remove);
    }
    if (!list[0] && empty) fg_row(group, empty, NULL, NULL);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 22);
    ListAdd *a = g_new0(ListAdd, 1);
    a->key = g_strdup(key);
    a->entry = entry;
    GtkWidget *add = gtk_button_new_with_label("Add");
    g_signal_connect_data(add, "clicked", G_CALLBACK(list_add), a, list_add_free, 0);
    g_signal_connect(entry, "activate", G_CALLBACK(list_add), a);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), add, FALSE, FALSE, 0);
    fg_row(group, add_title, NULL, box);
}

/* ---- provider actions ---- */

static void provider_update(const char *id, const char *field, JsonNode *value) {
    JsonObject *r = request("provider");
    json_object_set_string_member(r, "action", "update");
    json_object_set_string_member(r, "id", id);
    JsonObject *p = json_object_new();
    json_object_set_member(p, field, value);
    json_object_set_object_member(r, "provider", p);
    call(r, 15000, rebuild_on_reply, NULL);
}

static void enabled_toggled(GObject *sw, GParamSpec *spec, gpointer id) {
    (void)spec;
    JsonNode *v = json_node_new(JSON_NODE_VALUE);
    json_node_set_boolean(v, gtk_switch_get_active(GTK_SWITCH(sw)));
    provider_update(id, "enabled", v);
}

static void make_default(GtkButton *b, gpointer id) {
    (void)b;
    JsonObject *r = request("provider");
    json_object_set_string_member(r, "action", "current");
    json_object_set_string_member(r, "id", id);
    call(r, 15000, rebuild_on_reply, NULL);
}

static void remove_provider(GtkButton *b, gpointer id) {
    (void)b;
    JsonObject *r = request("provider");
    json_object_set_string_member(r, "action", "remove");
    json_object_set_string_member(r, "id", id);
    g_free(sub);
    sub = NULL;
    call(r, 15000, rebuild_on_reply, NULL);
}

static void save_key(GtkWidget *w, gpointer entry) {
    (void)w;
    const char *id = g_object_get_data(G_OBJECT(entry), "provider");
    JsonObject *r = request("set_key");
    json_object_set_string_member(r, "provider", id);
    json_object_set_string_member(r, "key", gtk_entry_get_text(GTK_ENTRY(entry)));
    gtk_entry_set_text(GTK_ENTRY(entry), "");
    call(r, 30000, message_on_reply, NULL);
}

static void forget_key(GtkButton *b, gpointer id) {
    (void)b;
    JsonObject *r = request("set_key");
    json_object_set_string_member(r, "provider", id);
    json_object_set_string_member(r, "key", "");
    call(r, 30000, message_on_reply, NULL);
}

static void fetch_models(GtkButton *b, gpointer id) {
    gtk_button_set_label(b, "Fetching…");
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
    JsonObject *r = request("fetch_models");
    json_object_set_string_member(r, "provider", id);
    call(r, 60000, message_on_reply, NULL);
}

static void model_chosen(GtkComboBox *combo, gpointer id) {
    g_autofree char *model = gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(combo));
    if (!model || !*model || g_object_get_data(G_OBJECT(combo), "filling")) return;
    JsonNode *v = json_node_new(JSON_NODE_VALUE);
    json_node_set_string(v, model);
    provider_update(id, "model", v);
}

static void model_typed(GtkEntry *entry, gpointer id) {
    const char *model = gtk_entry_get_text(entry);
    if (!*model) return;
    JsonNode *v = json_node_new(JSON_NODE_VALUE);
    json_node_set_string(v, model);
    provider_update(id, "model", v);
}

static void limit_changed(GtkSpinButton *spin, gpointer id) {
    JsonNode *v = json_node_new(JSON_NODE_VALUE);
    json_node_set_int(v, gtk_spin_button_get_value_as_int(spin) * 1000);
    provider_update(id, "daily_token_limit", v);
}

static void url_changed(GtkEntry *entry, gpointer id) {
    const char *url = gtk_entry_get_text(entry);
    if (!g_str_has_prefix(url, "https://") && !g_str_has_prefix(url, "http://127.0.0.1") &&
        !g_str_has_prefix(url, "http://localhost")) {
        fg_error("Use an https:// address, or http:// only for this computer (127.0.0.1 or localhost).");
        return;
    }
    JsonNode *v = json_node_new(JSON_NODE_VALUE);
    json_node_set_string(v, url);
    provider_update(id, "base_url", v);
}

static void signed_in(JsonObject *reply, const char *error, gpointer data) {
    signing_in = FALSE;
    message_on_reply(reply, error, data);
}

static void chatgpt_sign_in(GtkButton *b, gpointer data) {
    (void)data;
    signing_in = TRUE;
    gtk_button_set_label(b, "Finish signing in in your browser…");
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
    call(request("chatgpt_sign_in"), G_MAXINT, signed_in, NULL);
}

static void chatgpt_sign_out(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    call(request("chatgpt_sign_out"), 30000, message_on_reply, NULL);
}

static void show_agent(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    call(request("show"), 15000, NULL, NULL);
}

static void start_agent(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    const char *argv[] = {"stillo-agent", "--hide", NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
    g_timeout_add_seconds(2, refresh_once, NULL);
}

static void voice_install(GtkButton *b, gpointer data) {
    (void)data;
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
    gtk_button_set_label(b, "Setting up…");
    call(request("voice_install"), 30000, NULL, NULL);
}

static void doctor_done(JsonObject *reply, const char *error, gpointer data) {
    (void)data;
    doctor_running = FALSE;
    g_clear_pointer(&doctor_node, json_node_unref);
    if (reply && json_object_has_member(reply, "checks")) doctor_node = json_node_copy(json_object_get_member(reply, "checks"));
    if (error) fg_error(error);
    if (fg_settings_page == AGENT) fg_rebuild();
}

static void run_doctor(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    doctor_running = TRUE;
    g_free(sub);
    sub = g_strdup("vm");
    fg_rebuild();
    call(request("vm_doctor"), 120000, doctor_done, NULL);
}

/* ---- stillo-flint-setup: the one-click fix for what flint doctor reports ---- */

static gboolean fixing;
static char *fix_error; /* the end of stillo-flint-setup's output when it failed */
#define FLINT_POLICY "/srv/stillo/flint/home/config/config.yaml"

static void fix_done(GObject *source, GAsyncResult *res, gpointer data) {
    (void)data;
    GSubprocess *p = G_SUBPROCESS(source);
    char *out = NULL;
    GError *error = NULL;
    g_subprocess_communicate_utf8_finish(p, res, &out, NULL, &error);
    fixing = FALSE;
    g_clear_pointer(&fix_error, g_free);
    if (error) {
        fix_error = g_strdup(error->message);
        g_error_free(error);
    } else if (!g_subprocess_get_successful(p)) {
        /* Its last few lines say what went wrong (or what doctor still reports). */
        char **lines = g_strsplit(out ? g_strstrip(out) : "", "\n", -1);
        guint n = g_strv_length(lines), from = n > 4 ? n - 4 : 0;
        fix_error = g_strjoinv("\n", lines + from);
        g_strfreev(lines);
    }
    g_free(out);
    g_object_unref(p);
    run_doctor(NULL, NULL);
}

static void fix_clicked(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    GError *error = NULL;
    /* It asks for the administrator password itself (pkexec) for its one storage step. */
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error,
                                      "stillo-flint-setup", "all", NULL);
    if (!p) {
        fg_error(error->message);
        g_error_free(error);
        return;
    }
    fixing = TRUE;
    fg_rebuild();
    g_subprocess_communicate_utf8_async(p, NULL, NULL, fix_done, NULL);
}

static gboolean rerun_doctor(gpointer data) {
    (void)data;
    run_doctor(NULL, NULL);
    return G_SOURCE_REMOVE;
}

static gboolean flint_network_granted(void) {
    char *text = NULL;
    gboolean on = g_file_get_contents(FLINT_POLICY, &text, NULL, NULL) &&
                  (g_str_has_prefix(text, "allowUnrestrictedNetwork: true") ||
                   strstr(text, "\nallowUnrestrictedNetwork: true") != NULL);
    g_free(text);
    return on;
}

static gboolean network_toggled(GtkSwitch *sw, gboolean on, gpointer data) {
    (void)data;
    char *out = NULL;
    int status = 0;
    const char *argv[] = {"stillo-flint-setup", "network", on ? "on" : "off", NULL};
    GError *error = NULL;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out,
                      NULL, &status, &error) ||
        !g_spawn_check_wait_status(status, NULL)) {
        fg_error(error ? error->message : "Could not change the network setting. Set up the agent's computer first.");
        g_clear_error(&error);
        g_free(out);
        return TRUE; /* keep the switch where it was */
    }
    g_free(out);
    gtk_switch_set_state(sw, on);
    g_idle_add(rerun_doctor, NULL); /* network-policy changes with it; not from inside the switch's own signal */
    return TRUE;
}

static void open_state_file(GtkButton *b, gpointer name) {
    (void)b;
    g_autofree char *path = g_build_filename(g_get_user_state_dir(), "stillo", "agent", name, NULL);
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
        fg_error("Nothing has been logged yet.");
        return;
    }
    g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
    g_app_info_launch_default_for_uri(uri, NULL, NULL);
}

static void open_data_folder(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    g_autofree char *path = g_build_filename(g_get_user_data_dir(), "stillo", "agent", NULL);
    g_mkdir_with_parents(path, 0700);
    g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
    g_app_info_launch_default_for_uri(uri, NULL, NULL);
}

/* ---- the custom provider form ---- */

typedef struct {
    GtkWidget *name, *url, *model, *key;
} CustomForm;
static CustomForm custom_form;

static void custom_saved(JsonObject *reply, const char *error, gpointer key) {
    (void)reply;
    if (error) fg_error(error);
    else if (key) {
        JsonObject *r = request("set_key");
        json_object_set_string_member(r, "provider", g_object_get_data(G_OBJECT(key), "provider"));
        json_object_set_string_member(r, "key", g_object_get_data(G_OBJECT(key), "value"));
        call(r, 30000, message_on_reply, NULL);
    }
    if (key) g_object_unref(key);
    g_free(sub);
    sub = NULL;
    if (fg_settings_page == AGENT) fg_rebuild();
}

static void custom_add(GtkButton *b, gpointer data) {
    (void)b, (void)data;
    const char *name = gtk_entry_get_text(GTK_ENTRY(custom_form.name));
    const char *url = gtk_entry_get_text(GTK_ENTRY(custom_form.url));
    const char *model = gtk_entry_get_text(GTK_ENTRY(custom_form.model));
    const char *key = gtk_entry_get_text(GTK_ENTRY(custom_form.key));
    if (!*name || !*url) {
        fg_error("Give the provider a name and its address.");
        return;
    }
    if (!g_str_has_prefix(url, "https://") && !g_str_has_prefix(url, "http://127.0.0.1") &&
        !g_str_has_prefix(url, "http://localhost")) {
        fg_error("Use an https:// address, or http:// only for this computer (127.0.0.1 or localhost).");
        return;
    }
    g_autofree char *id = g_strdup_printf("custom-%08x", g_random_int());
    JsonObject *r = request("provider");
    json_object_set_string_member(r, "action", "update");
    json_object_set_string_member(r, "id", id);
    JsonObject *p = json_object_new();
    json_object_set_string_member(p, "name", name);
    json_object_set_string_member(p, "kind", "openai-chat");
    json_object_set_string_member(p, "base_url", url);
    json_object_set_string_member(p, "model", model);
    json_object_set_boolean_member(p, "enabled", TRUE);
    json_object_set_object_member(r, "provider", p);
    GObject *carry = NULL;
    if (*key) {
        carry = g_object_new(G_TYPE_OBJECT, NULL);
        g_object_set_data_full(carry, "provider", g_strdup(id), g_free);
        g_object_set_data_full(carry, "value", g_strdup(key), g_free);
    }
    call(r, 15000, custom_saved, carry);
}

static GtkWidget *form_entry(GtkWidget *group, const char *title, const char *detail, const char *placeholder,
                             gboolean secret) {
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(e), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(e), 30);
    if (secret) {
        gtk_entry_set_visibility(GTK_ENTRY(e), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(e), GTK_INPUT_PURPOSE_PASSWORD);
    }
    fg_row(group, title, detail, e);
    return e;
}

static void custom_page(GtkWidget *body) {
    fg_detail_header("Add a Provider", back);
    GtkWidget *g = fg_group(body, "OpenAI-compatible provider");
    custom_form.name = form_entry(g, "Name", NULL, "Together, Groq, LM Studio…", FALSE);
    custom_form.url = form_entry(g, "Address", "The API's base address, ending in /v1 for most", "https://api.example.com/v1", FALSE);
    custom_form.model = form_entry(g, "Model", "You can fetch the list once it is added", "model-name", FALSE);
    custom_form.key = form_entry(g, "API key", "Kept in your keyring", "Optional", TRUE);
    fg_row(g, "", NULL, button("Add Provider", G_CALLBACK(custom_add), NULL, TRUE));
}

/* ---- one provider ---- */

static const char *key_link(const char *id) {
    if (g_strcmp0(id, "anthropic") == 0) return "https://console.anthropic.com/settings/keys";
    if (g_strcmp0(id, "openai") == 0) return "https://platform.openai.com/api-keys";
    if (g_strcmp0(id, "venice") == 0) return "https://venice.ai/settings/api";
    if (g_strcmp0(id, "openrouter") == 0) return "https://openrouter.ai/keys";
    if (g_strcmp0(id, "subq") == 0) return "https://console.subq.ai";
    return NULL;
}

static void provider_page(GtkWidget *body, const char *id) {
    JsonObject *p = provider(id);
    if (!p) {
        back();
        return;
    }
    const char *kind = str(p, "kind");
    const char *name = str(p, "name");
    fg_detail_header(name, back);
    gboolean ready = flag(p, "ready");
    GtkWidget *g = fg_group(body, "Status");
    GtkWidget *on = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(on), flag(p, "enabled"));
    g_signal_connect_data(on, "notify::active", G_CALLBACK(enabled_toggled), g_strdup(id), free_data, 0);
    fg_row(g, "Use this provider", ready ? "Ready" : str(p, "why"), on);
    const char *current = str(obj(status(), "providers"), "current");
    if (g_strcmp0(current, id) != 0)
        fg_row(g, "Default for new chats", NULL, button("Use by Default", G_CALLBACK(make_default), (gpointer)g_intern_string(id), FALSE));
    else fg_row(g, "Default for new chats", "New chats start with this provider", NULL);

    if (g_strcmp0(kind, "chatgpt") == 0) {
        JsonObject *gpt = obj(status(), "chatgpt");
        GtkWidget *a = fg_group(body, "ChatGPT account");
        if (flag(gpt, "signed_in")) {
            g_autofree char *who = g_strdup_printf("Signed in%s%s · Using ChatGPT plan", str(gpt, "email") ? " as " : "",
                                                   str(gpt, "email") ? str(gpt, "email") : "");
            fg_row(a, "ChatGPT", who, button("Sign Out", G_CALLBACK(chatgpt_sign_out), NULL, FALSE));
            fg_row(a, "Usage", "Your plan's limits apply", button("Manage Usage", G_CALLBACK(open_uri),
                                                                   "https://chatgpt.com/settings/usage", FALSE));
        } else {
            GtkWidget *b = button(signing_in ? "Finish signing in in your browser…" : "Continue with ChatGPT",
                                  G_CALLBACK(chatgpt_sign_in), NULL, TRUE);
            gtk_widget_set_sensitive(b, !signing_in);
            fg_row(a, "Sign in", "Use your ChatGPT plan. Your browser opens to sign in; no password passes through Stillo.", b);
        }
    } else if (g_strcmp0(kind, "claude-cli") == 0) {
        GtkWidget *a = fg_group(body, "Claude Code");
        gboolean cli = flag(status(), "claude_cli");
        fg_row(a, "Claude Code", cli ? "Uses your installed claude command and its own sign-in (run claude once in a terminal to sign in)."
                                     : "Install Claude Code, then sign in by running claude once in a terminal.", NULL);
        fg_row(a, "How tools work", "The agent's tools reach Claude Code through a private bridge; approvals still ask you here.", NULL);
    } else {
        GtkWidget *a = fg_group(body, "API key");
        GtkWidget *entry = gtk_entry_new();
        gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
        gtk_entry_set_width_chars(GTK_ENTRY(entry), 30);
        gboolean local = g_strcmp0(id, "ollama") == 0;
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), local ? "Not needed for Ollama" : "Paste a key");
        g_object_set_data_full(G_OBJECT(entry), "provider", g_strdup(id), g_free);
        g_signal_connect(entry, "activate", G_CALLBACK(save_key), entry);
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), button("Save", G_CALLBACK(save_key), entry, TRUE), FALSE, FALSE, 0);
        fg_row(a, "Key", "Kept in your keyring, never in a file", box);
        if (!local) fg_row(a, "Forget the key", NULL, button("Forget", G_CALLBACK(forget_key), (gpointer)g_intern_string(id), FALSE));
        const char *link = key_link(id);
        if (link) fg_row(a, "Get a key", link, button("Open", G_CALLBACK(open_uri), (gpointer)link, FALSE));
        if (g_strcmp0(id, "anthropic") == 0)
            fg_row(a, "Using a Claude plan instead?", "Anthropic lets other apps use an API key only. To use your Claude plan, "
                   "choose the Claude Code provider, which runs your own claude command.", NULL);
    }

    GtkWidget *m = fg_group(body, "Model");
    GtkWidget *combo = gtk_combo_box_text_new_with_entry();
    g_object_set_data(G_OBJECT(combo), "filling", GINT_TO_POINTER(1));
    JsonArray *models = arr(p, "models");
    const char *model = str(p, "model");
    gboolean listed = FALSE;
    for (guint i = 0; models && i < json_array_get_length(models); i++) {
        const char *mm = json_array_get_string_element(models, i);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), mm, mm);
        if (g_strcmp0(mm, model) == 0) listed = TRUE;
    }
    if (model && *model && !listed) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), model, model);
    if (model && *model) gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), model);
    g_object_set_data(G_OBJECT(combo), "filling", NULL);
    g_signal_connect_data(combo, "changed", G_CALLBACK(model_chosen), g_strdup(id), free_data, 0);
    g_signal_connect_data(gtk_bin_get_child(GTK_BIN(combo)), "activate", G_CALLBACK(model_typed), g_strdup(id),
                          free_data, 0);
    fg_row(m, "Model", "Pick one, or type a name and press Enter", combo);
    if (g_strcmp0(kind, "claude-cli") != 0)
        fg_row(m, "Model list", "Ask the provider which models it offers",
               button("Refresh", G_CALLBACK(fetch_models), (gpointer)g_intern_string(id), FALSE));
    if (g_strcmp0(kind, "openai-chat") == 0) {
        GtkWidget *url = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(url), str(p, "base_url") ? str(p, "base_url") : "");
        gtk_entry_set_width_chars(GTK_ENTRY(url), 30);
        g_signal_connect_data(url, "activate", G_CALLBACK(url_changed), g_strdup(id), free_data, 0);
        fg_row(m, "Address", "Press Enter to save", url);
    }

    GtkWidget *l = fg_group(body, "Limits");
    GtkWidget *limit = gtk_spin_button_new_with_range(0, 100000, 50);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(limit), (double)num(p, "daily_token_limit") / 1000);
    g_signal_connect_data(limit, "value-changed", G_CALLBACK(limit_changed), g_strdup(id), free_data, 0);
    fg_row(l, "Daily limit (thousands of tokens)", "The agent stops for the day at this many tokens; 0 means no limit", limit);
    g_autofree char *used = g_strdup_printf("%" G_GINT64_FORMAT " tokens", num(obj(status(), "usage_today"), id));
    fg_row(l, "Used today", used, NULL);

    if (g_str_has_prefix(id, "custom-")) {
        GtkWidget *r = fg_group(body, "Remove");
        GtkWidget *b = button("Remove Provider", G_CALLBACK(remove_provider), (gpointer)g_intern_string(id), FALSE);
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "destructive-action");
        fg_row(r, "Remove this provider", "Its key is removed from your keyring too", b);
    }
}

/* ---- the agent's computer: flint doctor ---- */

static void vm_page(GtkWidget *body) {
    fg_detail_header("Agent's Computer Setup", back);
    JsonObject *vm = obj(status(), "vm");
    GtkWidget *g = fg_group(body, "FlintVM");
    const char *flint = str(status(), "flint");
    fg_row(g, "flint", flint ? flint : "Not found. Install FlintVM, or set its path below.", NULL);
    fg_row(g, "State", str(vm, "state") ? str(vm, "state") : "unknown", NULL);
    if (str(vm, "error")) fg_row(g, "Last error", str(vm, "error"), NULL);
    GtkWidget *c = fg_group(body, "Host checks");
    if (doctor_running) {
        GtkWidget *spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        fg_row(c, "Running flint doctor…", "This takes a few seconds", spin);
    } else if (doctor_node && JSON_NODE_HOLDS_ARRAY(doctor_node)) {
        JsonArray *checks = json_node_get_array(doctor_node);
        guint n = json_array_get_length(checks);
        if (!n) fg_row(c, "flint doctor gave no results", "Check that flint runs in a terminal", NULL);
        for (guint i = 0; i < n; i++) {
            JsonObject *k = json_array_get_object_element(checks, i);
            const char *st = str(k, "status");
            gboolean ok = g_strcmp0(st, "ok") == 0;
            GtkWidget *tile = fg_tile(ok ? "object-select-symbolic" : "dialog-warning-symbolic", ok ? "blue" : "orange");
            fg_icon_row(c, tile, str(k, "text") ? str(k, "text") : "", str(k, "fix") ? str(k, "fix") : (ok ? "OK" : NULL),
                        NULL, FALSE);
        }
    }
    char *setup = g_find_program_in_path("stillo-flint-setup");
    if (setup) {
        gboolean failing = FALSE;
        if (doctor_node && JSON_NODE_HOLDS_ARRAY(doctor_node)) {
            JsonArray *checks = json_node_get_array(doctor_node);
            for (guint i = 0; i < json_array_get_length(checks); i++)
                if (g_strcmp0(str(json_array_get_object_element(checks, i), "status"), "ok") != 0) failing = TRUE;
        }
        if (fixing) {
            GtkWidget *spin = gtk_spinner_new();
            gtk_spinner_start(GTK_SPINNER(spin));
            fg_row(c, "Setting up…", "Downloading and checking Firecracker, then running flint doctor", spin);
        } else if (failing || !doctor_node) {
            fg_row(c, "Fix automatically",
                   "Caps its memory (5 GB, no swap) and CPU, creates a 12 GB storage file (asks for your password once) "
                   "and installs a checked Firecracker. Internet access stays off.",
                   button("Set Up", G_CALLBACK(fix_clicked), NULL, TRUE));
        } else {
            /* Doctor passes, but setup also fetches what the VM is built from (and future setup steps). */
            fg_row(c, "Setup", "Checks every step again and adds anything missing, such as the VM's base image",
                   button("Run Setup Again", G_CALLBACK(fix_clicked), NULL, FALSE));
        }
        if (fix_error) fg_row(c, "Setup did not finish", fix_error, NULL);
        g_free(setup);
    }
    fg_row(c, "Check again", NULL, button("Run flint doctor", G_CALLBACK(run_doctor), NULL, FALSE));
    GtkWidget *s = fg_group(body, "Machine");
    GtkWidget *name = gtk_entry_new();
    g_settings_bind(prefs(), "vm-name", name, "text", G_SETTINGS_BIND_DEFAULT);
    fg_row(s, "Name", "flint creates it from the ai-desktop template the first time", name);
    GtkWidget *path = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(path), "Search PATH and ~/.local/bin");
    gtk_entry_set_width_chars(GTK_ENTRY(path), 30);
    g_settings_bind(prefs(), "flint-binary", path, "text", G_SETTINGS_BIND_DEFAULT);
    fg_row(s, "flint program", NULL, path);
    if (g_file_test(FLINT_POLICY, G_FILE_TEST_EXISTS)) {
        GtkWidget *net = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(net), flint_network_granted());
        g_signal_connect(net, "state-set", G_CALLBACK(network_toggled), NULL);
        fg_row(s, "Internet and network access",
               "Lets the agent's computer reach the Internet, your local network and this computer's network "
               "services. Off until you turn it on.",
               net);
    }
    fg_row(s, "Screen width", NULL, bound_spin("vm-width", 800, 3840, 16));
    fg_row(s, "Screen height", NULL, bound_spin("vm-height", 600, 2160, 16));
}

/* ---- the main page ---- */

typedef enum { CHECK_OK, CHECK_OFF, CHECK_NEEDED } Check;

static void check_row(GtkWidget *group, Check state, const char *title, const char *detail, GtkWidget *action) {
    GtkWidget *tile = state == CHECK_OK ? fg_tile("object-select-symbolic", "blue")
                    : state == CHECK_OFF ? fg_tile("media-playback-pause-symbolic", NULL)
                                         : fg_tile("dialog-warning-symbolic", "orange");
    fg_icon_row(group, tile, title, detail, action, FALSE);
}

static void setup_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Setup");
    if (!fg_indexing() && !status() && status_error) {
        check_row(g, CHECK_NEEDED, "The agent is not running", status_error, button("Start", G_CALLBACK(start_agent), NULL, TRUE));
        return;
    }
    if (!fg_indexing() && !status()) {
        GtkWidget *spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        fg_row(g, "Checking the agent…", NULL, spin);
        return;
    }
    JsonArray *list = arr(obj(status(), "providers"), "providers");
    const char *ready_name = NULL;
    for (guint i = 0; list && i < json_array_get_length(list); i++) {
        JsonObject *p = json_array_get_object_element(list, i);
        if (flag(p, "enabled") && flag(p, "ready") && !ready_name) ready_name = str(p, "name");
    }
    g_autofree char *pd = ready_name ? g_strdup_printf("%s is ready", ready_name) : NULL;
    check_row(g, ready_name ? CHECK_OK : CHECK_NEEDED, "Model provider",
              pd ? pd : "Sign in with ChatGPT, or add a key or Claude Code below, and switch it on", NULL);
    GtkWidget *dbl = bound_switch(desktop_prefs, "agent-double-shift");
    check_row(g, g_settings_get_boolean(desktop_prefs, "agent-double-shift") ? CHECK_OK : CHECK_OFF, "Open with a double tap of Shift",
              "Tap Shift twice quickly, on its own", dbl);
    JsonObject *desk = obj(status(), "desktop");
    gboolean wl = flag(desk, "wayland");
    gboolean shot = flag(desk, wl ? "grim" : "import");
    check_row(g, shot ? CHECK_OK : CHECK_NEEDED, "Screen context", shot ? "The agent can attach a screenshot when you ask"
                                              : (wl ? "Install grim to attach screenshots" : "Install ImageMagick to attach screenshots"), NULL);
    JsonObject *vm = obj(status(), "vm");
    gboolean vm_on = g_settings_get_boolean(prefs(), "vm-enabled");
    gboolean vm_ok = flag(vm, "available");
    const char *vm_why = flag(status(), "flint") || str(status(), "flint") ? str(vm, "why")
                                                                         : "Install FlintVM (the flint program), then check the setup";
    check_row(g, !vm_on ? CHECK_OFF : vm_ok ? CHECK_OK : CHECK_NEEDED, "Agent's own computer",
              !vm_on ? "Off. Turn it on under Browser and Computer Use." : vm_ok ? "FlintVM is installed" : vm_why,
              button("Check Setup", G_CALLBACK(run_doctor), NULL, FALSE));
    JsonObject *voice = obj(status(), "voice");
    gboolean voice_on = g_settings_get_boolean(prefs(), "voice-enabled");
    check_row(g, !voice_on ? CHECK_OFF : flag(voice, "ready") ? CHECK_OK : CHECK_NEEDED, "Voice input",
              flag(voice, "ready") ? "Vosk is set up on this computer"
                                   : (voice_on ? (str(voice, "why") ? str(voice, "why") : "Download the voice model below")
                                               : "Off. Turn it on below; the model downloads once."), NULL);
    if (g_settings_get_boolean(prefs(), "desktop-control")) {
        gboolean tool = flag(desk, "control");
        check_row(g, tool ? CHECK_OK : CHECK_NEEDED, "Desktop control", tool ? "Ready, limited to the apps you list below"
                                                   : (wl ? "Needs Stillo's own Wayland session" : "Install xdotool"), NULL);
    }
    fg_row(g, "Open the agent", NULL, button("Open", G_CALLBACK(show_agent), NULL, FALSE));
}

static void providers_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Model Providers");
    JsonArray *list = arr(obj(status(), "providers"), "providers");
    const char *current = str(obj(status(), "providers"), "current");
    if (!list) {
        const char *names[] = {"ChatGPT plan", "Claude", "Claude Code", "OpenAI API", "Venice", "Subquadratic", "OpenRouter",
                               "Ollama (on this computer)", NULL};
        for (int i = 0; names[i]; i++) fg_icon_row(g, fg_tile("network-server-symbolic", NULL), names[i], "Connect to the agent to set up", NULL, FALSE);
        return;
    }
    for (guint i = 0; i < json_array_get_length(list); i++) {
        JsonObject *p = json_array_get_object_element(list, i);
        const char *id = str(p, "id");
        gboolean on = flag(p, "enabled"), ready = flag(p, "ready");
        g_autofree char *detail = NULL;
        if (!on) detail = g_strdup("Off");
        else if (ready) detail = g_strdup_printf("Ready · %s%s", str(p, "model") && *str(p, "model") ? str(p, "model") : "",
                                                 g_strcmp0(current, id) == 0 ? " · Default" : "");
        else detail = g_strdup(str(p, "why") ? str(p, "why") : "Needs setting up");
        const char *icon = g_strcmp0(str(p, "kind"), "claude-cli") == 0 ? "utilities-terminal-symbolic"
                         : g_strcmp0(id, "ollama") == 0 ? "computer-symbolic" : "network-server-symbolic";
        GtkWidget *row = fg_icon_row(g, fg_tile(icon, on && ready ? "blue" : NULL), str(p, "name"), detail, fg_chevron(), TRUE);
        g_autofree char *name = g_strdup_printf("provider:%s", id);
        g_signal_connect(row, "clicked", G_CALLBACK(open_sub_clicked), (gpointer)g_intern_string(name));
    }
    GtkWidget *add = fg_icon_row(g, fg_tile("list-add-symbolic", NULL), "Add a Provider", "Any OpenAI-compatible API",
                                 fg_chevron(), TRUE);
    g_signal_connect(add, "clicked", G_CALLBACK(open_sub_clicked), "custom");
}

static void behavior_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Behavior");
    static const char *const effort_ids[] = {"low", "medium", "high", "xhigh", "max", NULL};
    static const char *const effort_labels[] = {"Low", "Medium", "High", "Extra high", "Maximum", NULL};
    fg_row(g, "Thinking effort", "How hard Claude models think before answering", bound_combo("effort", effort_ids, effort_labels));
    fg_row(g, "Sub-agents at once", "How many helpers one request may run in parallel; 0 turns them off",
           bound_spin("max-subagents", 0, 8, 1));
    fg_row(g, "Show the agent when it needs you", "Brings the overlay back for an approval", bound_switch(prefs(), "show-on-approval"));
    fg_row(g, "Animations", NULL, bound_switch(prefs(), "animations"));
    fg_row(g, "Close the overlay when another window is used", "Clicking another window, Alt+Tab or the dock closes it; the app window stays",
           bound_switch(prefs(), "hide-on-focus-loss"));
}

static void commands_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Local Commands");
    static const char *const ids[] = {"ask", "allowlist", "never", NULL};
    static const char *const labels[] = {"Ask every time", "Run allowed commands without asking", "Never", NULL};
    fg_row(g, "Running commands", "Commands run as you, in the project folder or your home folder",
           bound_combo("command-policy", ids, labels));
    fg_row(g, "Allowed commands", "Patterns like git status or ls *. A command with ; | & $ or redirects always asks.", NULL);
    list_editor(g, "command-allowlist", "Allow a command", "git status", "None yet. “Always allow” on an approval adds one.");
}

static void access_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Browser and Computer Use");
    fg_row(g, "Agent's own computer", "A FlintVM desktop with a browser that the agent controls. You can watch and use it in the overlay.",
           bound_switch(prefs(), "vm-enabled"));
    GtkWidget *vm = fg_icon_row(g, fg_tile("computer-symbolic", NULL), "Agent's computer setup", "flint, KVM and the machine's size",
                                fg_chevron(), TRUE);
    g_signal_connect(vm, "clicked", G_CALLBACK(open_sub_clicked), "vm");
    static const char *const site_ids[] = {"ask", "allow", "block", NULL};
    static const char *const site_labels[] = {"Ask me", "Allow", "Block", NULL};
    fg_row(g, "Other websites", "Sites on neither list below", bound_combo("other-sites", site_ids, site_labels));

    GtkWidget *a = fg_group(body, "Allowed Websites");
    list_editor(a, "allowed-sites", "Allow a site", "example.com or *.example.com", "None");
    GtkWidget *b = fg_group(body, "Blocked Websites");
    list_editor(b, "blocked-sites", "Block a site", "example.com", "None. Blocks win over allows.");

    GtkWidget *s = fg_group(body, "Your Screen");
    static const char *const cap_ids[] = {"ask", "allow", "never", NULL};
    static const char *const cap_labels[] = {"Ask me", "Allow", "Never", NULL};
    fg_row(s, "Screenshots by the agent", "You can always attach one yourself", bound_combo("screen-capture", cap_ids, cap_labels));
    fg_row(s, "Desktop control", "Let the agent click and type in the apps listed below. Each action asks first.",
           bound_switch(prefs(), "desktop-control"));
    list_editor(s, "desktop-apps", "Allow an app", "org.gnome.TextEditor", "No apps: desktop control stays off everywhere.");
}

static void voice_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Voice Input");
    fg_row(g, "Dictation", "Speech is recognized on this computer with Vosk; nothing is sent anywhere",
           bound_switch(prefs(), "voice-enabled"));
    GtkWidget *model = gtk_combo_box_text_new_with_entry();
    static const char *const models[] = {"vosk-model-small-en-us-0.15", "vosk-model-en-us-0.22-lgraph", "vosk-model-small-de-0.15",
                                         "vosk-model-small-fr-0.22", "vosk-model-small-es-0.42", "vosk-model-small-it-0.22", NULL};
    for (int i = 0; models[i]; i++) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(model), models[i], models[i]);
    g_settings_bind(prefs(), "voice-model", gtk_bin_get_child(GTK_BIN(model)), "text", G_SETTINGS_BIND_DEFAULT);
    fg_row(g, "Voice model", "Small models are about 40–50 MB", model);
    JsonObject *voice = obj(status(), "voice");
    if (flag(voice, "ready")) {
        fg_row(g, "Voice model installed", NULL, button("Reinstall", G_CALLBACK(voice_install), NULL, FALSE));
    } else {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        voice_label = gtk_label_new(NULL);
        gtk_label_set_xalign(GTK_LABEL(voice_label), 1);
        gtk_style_context_add_class(gtk_widget_get_style_context(voice_label), "fg-detail");
        voice_bar = gtk_progress_bar_new();
        gtk_box_pack_start(GTK_BOX(box), button("Download and Set Up", G_CALLBACK(voice_install), NULL, TRUE), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), voice_bar, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), voice_label, FALSE, FALSE, 0);
        const char *why = str(voice, "why");
        fg_row(g, "Set up Vosk", why ? why : "Installs Vosk in a private Python environment and downloads the model", box);
    }
}

static void quick_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Quick Bar and Selected Text");
    static const char *const style_ids[] = {"compact", "full", NULL};
    static const char *const style_labels[] = {"Compact bar", "Full chat", NULL};
    fg_row(g, "Double Shift opens", "The compact bar grows into the full chat once you send something",
           bound_combo("overlay-style", style_ids, style_labels));
    fg_row(g, "Actions for selected text", "Offers Explain, Rewrite, Translate and Summarize for the text selected in the "
           "app you came from. The text is sent only when you pick one.", bound_switch(prefs(), "selection-actions"));
}

static const char *const language_names[] = {
    "Arabic", "Bulgarian", "Catalan", "Chinese", "Croatian", "Czech", "Danish", "Dutch", "English", "Estonian", "Finnish",
    "French", "German", "Greek", "Hebrew", "Hindi", "Hungarian", "Indonesian", "Italian", "Japanese", "Korean", "Latvian",
    "Lithuanian", "Norwegian", "Persian", "Polish", "Portuguese", "Romanian", "Russian", "Serbian", "Slovak", "Slovenian",
    "Spanish", "Swedish", "Thai", "Turkish", "Ukrainian", "Vietnamese", NULL};

static GtkWidget *language_combo(const char *key, const char *first_id, const char *first_label) {
    GtkWidget *w = gtk_combo_box_text_new();
    if (first_id) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(w), first_id, first_label);
    for (int i = 0; language_names[i]; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(w), language_names[i], language_names[i]);
    g_settings_bind(prefs(), key, w, "active-id", G_SETTINGS_BIND_DEFAULT);
    return w;
}

static void translate_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Translate");
    const char *now = str(status(), "translate_to");
    g_autofree char *system = now ? g_strdup_printf("System language (%s)", now) : g_strdup("System language");
    g_autofree char *current = g_settings_get_string(prefs(), "translate-language");
    fg_row(g, "Translate into", NULL, language_combo("translate-language", "", *current || !now ? "System language" : system));
    fg_row(g, "Text already in that language", "Is translated into this one instead", language_combo("translate-fallback", NULL, NULL));
    fg_row(g, "Translate in right-click menus", "Adds Translate for selected text in GTK 3 apps. Takes effect in apps "
           "started after you next sign in.", bound_switch(prefs(), "context-menu-translate"));
    g_autofree char *accel = NULL;
    GSettingsSchema *keys = schema("org.stillo.desktop.keybindings");
    if (keys && g_settings_schema_has_key(keys, "agent-translate")) {
        g_autoptr(GSettings) kb = g_settings_new("org.stillo.desktop.keybindings");
        g_auto(GStrv) v = g_settings_get_strv(kb, "agent-translate");
        guint k = 0;
        GdkModifierType mods = 0;
        if (v[0]) gtk_accelerator_parse(v[0], &k, &mods);
        if (k) accel = gtk_accelerator_get_label(k, mods);
    }
    if (keys) g_settings_schema_unref(keys);
    fg_row(g, "Translate shortcut", accel ? accel : "Off. Set one in Keyboard settings.", NULL);
}

static void image_models_got(JsonObject *reply, const char *error, gpointer combo) {
    if (!GTK_IS_COMBO_BOX_TEXT(combo)) return;
    JsonArray *list = arr(reply, "models");
    if (error || str(reply, "message")) fg_error(error ? error : str(reply, "message"));
    for (guint i = 0; list && i < json_array_get_length(list); i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), json_array_get_string_element(list, i));
    if (list && json_array_get_length(list)) gtk_combo_box_popup(GTK_COMBO_BOX(combo));
    g_object_unref(combo);
}

static void image_models_fetch(GtkButton *b, gpointer combo) {
    (void)b;
    g_autofree char *provider = g_settings_get_string(prefs(), "image-provider");
    if (!*provider) return;
    JsonObject *r = request("image_models");
    json_object_set_string_member(r, "provider", provider);
    call(r, 60000, image_models_got, g_object_ref(combo));
}

static void images_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Images");
    GtkWidget *provider = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(provider), "", "Off");
    JsonArray *list = arr(obj(status(), "providers"), "providers");
    for (guint i = 0; list && i < json_array_get_length(list); i++) {
        JsonObject *p = json_array_get_object_element(list, i);
        if (g_strcmp0(str(p, "kind"), "openai-chat") == 0 && flag(p, "enabled"))
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(provider), str(p, "id"), str(p, "name"));
    }
    g_settings_bind(prefs(), "image-provider", provider, "active-id", G_SETTINGS_BIND_DEFAULT);
    fg_row(g, "Create images with", "Uses that provider's key. OpenAI and Venice offer image models; turn the "
           "provider on above first.", provider);
    g_autofree char *chosen = g_settings_get_string(prefs(), "image-provider");
    if (!*chosen) return;
    GtkWidget *model = gtk_combo_box_text_new_with_entry();
    static const char *const suggestions[] = {"gpt-image-2", "gpt-image-1", "flux-dev", "hidream", "qwen-image", NULL};
    for (int i = 0; suggestions[i]; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(model), suggestions[i]);
    g_settings_bind(prefs(), "image-model", gtk_bin_get_child(GTK_BIN(model)), "text", G_SETTINGS_BIND_DEFAULT);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(box), model, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), button("List Models", G_CALLBACK(image_models_fetch), model, FALSE), FALSE, FALSE, 0);
    fg_row(g, "Image model", "Pick one or type its name", box);
    GtkWidget *size = gtk_combo_box_text_new_with_entry();
    static const char *const sizes[] = {"1024x1024", "1536x1024", "1024x1536", "512x512", NULL};
    for (int i = 0; sizes[i]; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(size), sizes[i]);
    g_settings_bind(prefs(), "image-size", gtk_bin_get_child(GTK_BIN(size)), "text", G_SETTINGS_BIND_DEFAULT);
    fg_row(g, "Size", "Width x height. Some models choose their own size.", size);
    JsonObject *img = obj(status(), "images");
    if (img) fg_row(g, flag(img, "ready") ? "Ready" : "Not ready yet",
                    flag(img, "ready") ? "The image button in the chat and the agent's generate_image tool work."
                                       : str(img, "why"), NULL);
}

static void privacy_section(GtkWidget *body) {
    GtkWidget *g = fg_group(body, "Privacy");
    fg_row(g, "Action log", "Every command, site and screen action the agent took or asked for",
           button("Open", G_CALLBACK(open_state_file), "actions.log", FALSE));
    fg_row(g, "Chats and projects", "Stored only on this computer", button("Show Folder", G_CALLBACK(open_data_folder), NULL, FALSE));
}

void fg_agent_page(GtkWidget *body) {
    if (!desktop_prefs) desktop_prefs = g_settings_new("org.stillo.desktop");
    voice_bar = voice_label = NULL;
    if (!fg_indexing() && !status() && !status_pending) refresh();
    if (!fg_indexing() && sub) {
        if (g_str_has_prefix(sub, "provider:")) {
            provider_page(body, sub + strlen("provider:"));
            return;
        }
        if (g_str_equal(sub, "custom")) {
            custom_page(body);
            return;
        }
        if (g_str_equal(sub, "vm")) {
            vm_page(body);
            return;
        }
    }
    setup_section(body);
    providers_section(body);
    behavior_section(body);
    quick_section(body);
    translate_section(body);
    images_section(body);
    commands_section(body);
    access_section(body);
    voice_section(body);
    privacy_section(body);
}
#endif
