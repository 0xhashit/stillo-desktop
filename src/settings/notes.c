#include "settings.h"
#include <string.h>
#ifdef HAVE_JSON_GLIB
#include <json-glib/json-glib.h>
#endif

/* Settings > Notes: the options of Stillo Notes (org.stillo.notes), which ships as its own package. The desktop
 * side of Notes (widget, overview search, Super+N) is the Notes plugin, switched here through the plugin host. */

#ifdef STILLO_APP_PREFERENCES
#define NOTES_PROGRAM "/proc/self/exe"
#else
#define NOTES_PROGRAM "stillo-notes"
#endif
#define NOTES_PLUGIN "org.stillo.NotesDesktop"

static GSettings *notes;

static GSettings *notes_settings(void) {
#ifdef STILLO_APP_PREFERENCES
    extern GSettings *notes_prefs;
    notes = notes_prefs;
#else
    if (notes) return notes;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.notes", TRUE) : NULL;
    if (schema) notes = g_settings_new_full(schema, NULL, NULL);
#endif
    return notes;
}

gboolean fg_notes_available(void) {
    return notes_settings() != NULL;
}

static char *notes_dir(void) {
    const char *env = g_getenv("STILLO_NOTES_DIR");
    return env && *env ? g_strdup(env) : g_build_filename(g_get_user_data_dir(), "stillo", "notes", NULL);
}

#ifndef STILLO_APP_PREFERENCES
static gboolean plugin_enabled(void) {
    g_autoptr(GSettings) desktop = g_settings_new("org.stillo.desktop");
    g_auto(GStrv) ids = g_settings_get_strv(desktop, "enabled-plugins");
    return g_strv_contains((const char *const *)ids, NOTES_PLUGIN);
}

static void plugin_done(GObject *source, GAsyncResult *result, gpointer unused) {
    (void)unused;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (error) fg_error(error->message);
}

static gboolean plugin_toggled(GtkSwitch *s, gboolean on, gpointer unused) {
    (void)s; (void)unused;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus)
        g_dbus_connection_call(bus, "org.stillo.Plugins", "/org/stillo/Plugins", "org.stillo.Plugins1", "SetEnabled",
                               g_variant_new("(sb)", NOTES_PLUGIN, on), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL,
                               plugin_done, NULL);
    /* Notes itself never turns the plugin on again once someone chose. */
    g_settings_set_boolean(notes, "desktop-integration-offered", TRUE);
    return FALSE;
}

static void open_plugin(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    fg_plugins_select(NOTES_PLUGIN);
    fg_show_page(PLUGINS);
}

static void open_agent(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    fg_show_page(AGENT);
}
#endif
static void quick_folder_changed(GtkComboBox *box, gpointer unused) {
    (void)unused;
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_string(notes, "quick-folder", id);
}

static void scale_changed(GtkComboBox *box, gpointer unused) {
    (void)unused;
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_double(notes, "text-scale", g_ascii_strtod(id, NULL));
}

static void show_folder(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    g_autofree char *dir = notes_dir();
    g_mkdir_with_parents(dir, 0700);
    g_autofree char *uri = g_filename_to_uri(dir, NULL, NULL);
    gtk_show_uri_on_window(fg_settings_window, uri, GDK_CURRENT_TIME, NULL);
}

static GtkWidget *bound_switch(const char *key) {
    GtkWidget *s = gtk_switch_new();
    g_settings_bind(notes, key, s, "active", G_SETTINGS_BIND_DEFAULT);
    return s;
}

static GtkWidget *link_button(const char *text, GCallback cb) {
    GtkWidget *b = gtk_button_new_with_label(text);
    g_signal_connect(b, "clicked", cb, NULL);
    return b;
}

static void start_transcript(GtkButton *b, gpointer data) {
    (void)b; (void)data;
    g_autoptr(GError) e = NULL;
    const char *argv[] = {NOTES_PROGRAM, "--transcribe", NULL};
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &e)) fg_error(e->message);
}

/* ---------------------------------------------------------------- Whisper: punctuation and capitals */

static const struct { const char *id, *file, *label; } whisper_models[] = {
    {"base", "ggml-base.bin", "Fast · 148 MB"},
    {"small", "ggml-small-q5_1.bin", "Balanced · 190 MB"},
    {"large-v3-turbo", "ggml-large-v3-turbo-q5_0.bin", "Best · 574 MB"},
};

static gboolean whisper_have(const char *id) {
    for (guint i = 0; i < G_N_ELEMENTS(whisper_models); i++) {
        if (!g_str_equal(whisper_models[i].id, id)) continue;
        g_autofree char *path = g_build_filename(g_get_user_data_dir(), "stillo", "agent", "whisper", whisper_models[i].file, NULL);
        return g_file_test(path, G_FILE_TEST_EXISTS);
    }
    return FALSE;
}

static GSubprocess *whisper_fetch_proc;
static char *whisper_fetch_status;

static void whisper_fetch_line(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GDataInputStream *in = G_DATA_INPUT_STREAM(src);
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(in, res, NULL, NULL);
    if (!line) {
        g_object_unref(in);
        return;
    }
    if (g_str_has_prefix(line, "progress ")) {
        double f = g_ascii_strtod(line + 9, NULL);
        g_free(whisper_fetch_status);
        whisper_fetch_status = g_strdup_printf("Downloading the model… %d%%", (int)(f * 100));
        fg_refresh_later();
    }
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, whisper_fetch_line, NULL);
}

static void whisper_fetched(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    g_autoptr(GError) e = NULL;
    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &e))
        fg_error("The Whisper model could not be downloaded. Check the connection and try again.");
    g_clear_object(&whisper_fetch_proc);
    g_clear_pointer(&whisper_fetch_status, g_free);
    fg_refresh_later();
}

static void whisper_changed(GtkComboBox *box, gpointer unused) {
    (void)unused;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || whisper_fetch_proc) return;
    if (!*id || whisper_have(id)) {
        g_settings_set_string(notes, "whisper-model", id);
        return;
    }
    /* Notes downloads and checks it, then chooses it */
    g_autoptr(GError) e = NULL;
    whisper_fetch_proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &e, NOTES_PROGRAM, "--whisper-model", id, NULL);
    if (!whisper_fetch_proc) {
        fg_error(e->message);
        return;
    }
    whisper_fetch_status = g_strdup("Downloading the model…");
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(whisper_fetch_proc));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, whisper_fetch_line, NULL);
    g_subprocess_wait_check_async(whisper_fetch_proc, NULL, whisper_fetched, NULL);
    fg_refresh_later();
}

static void whisper_row(GtkWidget *group) {
    g_autofree char *bin = g_find_program_in_path("whisper-server");
    if (!bin) {
        fg_row(group, "Punctuation and capitals",
               "Install whisper-cpp to have Whisper add punctuation and capitals to dictation and call transcripts, "
               "on this computer. With ggml-cuda it runs on an NVIDIA graphics card.", NULL);
        return;
    }
    g_autofree char *now = g_settings_get_string(notes, "whisper-model");
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "", "Off");
    for (guint i = 0; i < G_N_ELEMENTS(whisper_models); i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), whisper_models[i].id, whisper_models[i].label);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), now);
    gtk_widget_set_sensitive(combo, whisper_fetch_proc == NULL);
    g_signal_connect(combo, "changed", G_CALLBACK(whisper_changed), NULL);
    const char *detail = whisper_fetch_status ? whisper_fetch_status
                         : "Whisper rewrites each phrase with punctuation and capitals, a moment after you say it, on "
                           "this computer. Larger models are more accurate; the model is downloaded once.";
    fg_row(group, "Punctuation and capitals", detail, combo);
}

/* ---------------------------------------------------------------- voices named in call transcripts */

#ifdef HAVE_JSON_GLIB
static char *voices_path(void) { return g_build_filename(g_get_user_data_dir(), "stillo", "notes-voices.json", NULL); }

static JsonParser *voices_read(JsonArray **list) {
    JsonParser *p = json_parser_new();
    g_autofree char *path = voices_path();
    *list = NULL;
    if (json_parser_load_from_file(p, path, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
        JsonObject *root = json_node_get_object(json_parser_get_root(p));
        if (json_object_has_member(root, "voices")) *list = json_object_get_array_member(root, "voices");
    }
    return p;
}

static void forget_voice(GtkButton *b, gpointer data) {
    (void)b;
    const char *id = data;
    JsonArray *list;
    g_autoptr(JsonParser) p = voices_read(&list);
    for (guint i = 0; list && i < json_array_get_length(list); i++) {
        JsonObject *o = json_array_get_object_element(list, i);
        if (o && g_strcmp0(json_object_get_string_member_with_default(o, "id", ""), id) == 0) {
            json_array_remove_element(list, i);
            break;
        }
    }
    g_autoptr(JsonGenerator) gen = json_generator_new();
    json_generator_set_root(gen, json_parser_get_root(p));
    g_autofree char *text = json_generator_to_data(gen, NULL), *path = voices_path();
    g_autoptr(GError) e = NULL;
    if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &e)) fg_error(e->message);
    fg_refresh_later();
}

static void voices_rows(GtkWidget *group) {
    JsonArray *list;
    g_autoptr(JsonParser) p = voices_read(&list);
    guint n = list ? json_array_get_length(list) : 0;
    if (!n) {
        fg_row(group, "Remembered voices", "None yet. Name a speaker during a call to have Notes recognize them later.", NULL);
        return;
    }
    for (guint i = 0; i < n; i++) {
        JsonObject *o = json_array_get_object_element(list, i);
        const char *name = o ? json_object_get_string_member_with_default(o, "name", "") : "";
        const char *id = o ? json_object_get_string_member_with_default(o, "id", "") : "";
        if (!*name || !*id) continue;
        double seconds = json_object_get_double_member_with_default(o, "weight", 0) / 100;
        g_autofree char *detail = seconds >= 60 ? g_strdup_printf("Voice %s · learned from %.0f minutes of speech", id, seconds / 60)
                                                : g_strdup_printf("Voice %s · learned from %.0f seconds of speech", id, seconds);
        GtkWidget *forget = gtk_button_new_with_label("Forget");
        gtk_style_context_add_class(gtk_widget_get_style_context(forget), "destructive-action");
        g_signal_connect_data(forget, "clicked", G_CALLBACK(forget_voice), g_strdup(id), (GClosureNotify)(void (*)(void))g_free, 0);
        fg_row(group, name, detail, forget);
    }
}
#endif

/* ---------------------------------------------------------------- Notion */

static gboolean signing_in;
static GFileMonitor *ini_monitor;

static char *ini_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "notes", "notion.ini", NULL);
}

static char *ini_get(const char *group, const char *key) {
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *path = ini_path();
    if (!g_key_file_load_from_file(k, path, 0, NULL)) return NULL;
    return g_key_file_get_string(k, group, key, NULL);
}

static void ini_changed(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent ev, gpointer data) {
    (void)m; (void)f; (void)o; (void)data;
    if (ev == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || ev == G_FILE_MONITOR_EVENT_DELETED || ev == G_FILE_MONITOR_EVENT_CREATED)
        if (fg_settings_page == NOTES) fg_refresh_later();
}

static void sign_in_done(GObject *source, GAsyncResult *result, gpointer unused) {
    (void)unused;
    g_autofree char *out = NULL, *err = NULL;
    g_autoptr(GError) error = NULL;
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, &err, &error);
    signing_in = FALSE;
    if (error) fg_error(error->message);
    else if (!g_subprocess_get_successful(G_SUBPROCESS(source)) && err && *err) fg_error(g_strstrip(err));
    if (fg_settings_page == NOTES) fg_refresh_later();
}

static void notion_sign_in(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    g_autoptr(GError) error = NULL;
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error,
                                      NOTES_PROGRAM, "--notion-sign-in", NULL);
    if (!p) {
        fg_error(error->message);
        return;
    }
    signing_in = TRUE;
    g_subprocess_communicate_utf8_async(p, NULL, NULL, sign_in_done, NULL);
    g_object_unref(p);
    fg_refresh_later();
}

static void notion_run(GtkButton *b, gpointer flag) {
    (void)b;
    const char *argv[] = {NOTES_PROGRAM, flag, NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error)) fg_error(error->message);
}

static void sync_group(GtkWidget *body) {
    if (!ini_monitor) {
        g_autofree char *path = ini_path();
        g_autoptr(GFile) f = g_file_new_for_path(path);
        ini_monitor = g_file_monitor_file(f, G_FILE_MONITOR_NONE, NULL, NULL);
        if (ini_monitor) g_signal_connect(ini_monitor, "changed", G_CALLBACK(ini_changed), NULL);
    }
    GtkWidget *group = fg_group(body, "Sync");
    g_autofree char *workspace = ini_get("account", "workspace");
    g_autofree char *needs = ini_get("account", "needs-sign-in");
    if (signing_in) {
        GtkWidget *spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        fg_row(group, "Notion", "Finish signing in in your browser, then come back here.", spin);
    } else if (!workspace || needs) {
        GtkWidget *b = gtk_button_new_with_label("Sign In…");
        g_signal_connect(b, "clicked", G_CALLBACK(notion_sign_in), NULL);
        fg_row(group, "Notion",
               needs ? "Notion signed Notes out. Sign in again to keep syncing."
                     : "Keep notes in Notion and read your Notion pages in Notes. You sign in through your browser; "
                       "Notes uses Notion’s own connection, so no developer app or key is needed.",
               b);
    } else {
        g_autofree char *detail = g_strdup_printf("Signed in to %s. The sign-in is kept in the keyring.", workspace);
        GtkWidget *b = gtk_button_new_with_label("Sign Out");
        g_signal_connect(b, "clicked", G_CALLBACK(notion_run), "--notion-sign-out");
        fg_row(group, "Notion", detail, b);
    }
    if (workspace && !needs && !signing_in) {
        fg_row(group, "Keep notes in Notion",
               "Every note gets a page under “Stillo Notes” in your workspace, folders become pages there, and edits "
               "on either side come across while Notes is open. When both sides changed, nothing is lost: the Notion "
               "version becomes a note of its own.",
               bound_switch("notion-sync"));
        GtkWidget *now = gtk_button_new_with_label("Sync Now");
        g_signal_connect(now, "clicked", G_CALLBACK(notion_run), "--sync-now");
        fg_row(group, "Sync with Notion now", "Notes also syncs on its own every ten minutes and a few seconds after you type.", now);
    }
}

/* The agent's Vosk setup, as Notes finds it. */
static const char *dictation_state(void) {
    g_autofree char *agent = g_find_program_in_path("stillo-agent");
    if (!agent) return "Install stillo-agent to dictate. Notes uses its offline speech recognition (Vosk).";
    g_autofree char *py = g_build_filename(g_get_user_data_dir(), "stillo", "agent", "vosk", "venv", "bin", "python3", NULL);
    if (!g_file_test(py, G_FILE_TEST_IS_EXECUTABLE))
        return "Not set up yet: the first time you press the microphone, Stillo Agent downloads Vosk and its speech "
               "model (about 40 MB). Everything is recognized on this computer.";
    return "Ready. Speech is recognized on this computer with Stillo Agent’s Vosk model; the model is chosen in "
           "Settings > Agent.";
}

static gint compare_folders(gconstpointer a, gconstpointer b) {
    return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

static void agent_groups(GtkWidget *body, gboolean agent) {
#ifdef STILLO_APP_PREFERENCES
    if (!agent) return;
#endif
    GtkWidget *voice = fg_group(body, "Dictation");
    fg_row(voice, "Show the dictation button", dictation_state(), agent ? bound_switch("dictation") : NULL);
    if (agent) whisper_row(voice);
#ifndef STILLO_APP_PREFERENCES
    if (agent) fg_row(voice, "Speech model", "Choose the language model in the agent’s Voice settings.",
                      link_button("Agent Settings", G_CALLBACK(open_agent)));
#endif
    GtkWidget *calls = fg_group(body, "Call Transcripts");
    fg_row(calls, "Transcribe calls",
           agent ? "Choose Transcribe a Call in the Notes menu, or press Ctrl+Shift+T. What the call app plays (Meet or "
                   "Teams in your browser, Zoom, Discord…) is written into a note as it is said, on this computer. A "
                   "red dot stays on screen while it runs."
                 : "Install stillo-agent: calls are transcribed with its offline speech recognition.",
           agent ? link_button("Start", G_CALLBACK(start_transcript)) : NULL);
    if (agent) {
        fg_row(calls, "Include my microphone", "Your own words are written as “Me”. Use headphones, so the call is not heard twice.",
               bound_switch("call-mic"));
        fg_row(calls, "Tell speakers apart",
               "Lines from the call are grouped by voice: Speaker 1, Speaker 2… Click one in the call window to name them. "
               "Uses a small voice model (13 MB, downloaded once), on this computer.",
               bound_switch("call-speakers"));
        fg_row(calls, "Summarize when the call ends", "Stillo Agent adds a summary, the decisions and the action items.",
               bound_switch("call-summary"));
    }

#ifdef HAVE_JSON_GLIB
    if (agent) {
        GtkWidget *voices = fg_group(body, "Remembered Voices");
        voices_rows(voices);
    }
#endif

    GtkWidget *ai = fg_group(body, "Stillo Agent");
    fg_row(ai, "Agent actions",
           agent ? "Summarize, Action Items, Suggest Title, Rewrite, Proofread, Make Shorter and Translate, with the model "
                   "chosen in Settings > Agent. The note is sent to that model only when you choose an action."
                 : "Install stillo-agent to summarize notes, find action items, rewrite and translate.",
           agent ? bound_switch("agent-actions") : NULL);
}

void fg_notes_page(GtkWidget *body) {
    if (!notes_settings()) return;
    g_autofree char *dir = notes_dir();
    g_autofree char *agent_path = g_find_program_in_path("stillo-agent");
    gboolean agent = agent_path && !g_getenv("STILLO_NOTES_NO_AGENT");

#ifdef STILLO_APP_PREFERENCES
    GtkWidget *quick = fg_group(body, "Quick Notes");
#else
    GtkWidget *quick = fg_group(body, "Quick Notes and the Desktop");
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), plugin_enabled());
    g_signal_connect(sw, "state-set", G_CALLBACK(plugin_toggled), NULL);
    fg_row(quick, "Notes widget, search and Super+N",
           "A desktop widget with your pinned and recent notes, notes in the overview search (type “note …” to save "
           "one), and Quick Note on Super+N.", sw);
#endif
    GtkWidget *folder = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(folder), "", "Notes");
    g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
    const char *name;
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    while (d && (name = g_dir_read_name(d))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        if (name[0] != '.' && g_file_test(path, G_FILE_TEST_IS_DIR)) g_ptr_array_add(names, g_strdup(name));
    }
    g_ptr_array_sort(names, compare_folders);
    for (guint i = 0; i < names->len; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(folder), names->pdata[i], names->pdata[i]);
    g_ptr_array_unref(names);
    g_autofree char *chosen = g_settings_get_string(notes, "quick-folder");
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(folder), chosen)) gtk_combo_box_set_active_id(GTK_COMBO_BOX(folder), "");
    g_signal_connect(folder, "changed", G_CALLBACK(quick_folder_changed), NULL);
    fg_row(quick, "Save quick notes in", "Choose a folder for new quick notes.", folder);
#ifndef STILLO_APP_PREFERENCES
    fg_row(quick, "Shortcut and widget options",
           "Change Super+N, or how many notes the widget shows, on the plugin’s page.", link_button("Open", G_CALLBACK(open_plugin)));
#endif
    sync_group(body);

    GtkWidget *writing = fg_group(body, "Writing");
    GtkWidget *scale = gtk_combo_box_text_new();
    static const char *const scales[][2] = {{"0.9", "Smaller"}, {"1.0", "Default"}, {"1.15", "Larger"}, {"1.3", "Largest"}};
    double now = g_settings_get_double(notes, "text-scale");
    const char *active = "1.0";
    for (guint i = 0; i < G_N_ELEMENTS(scales); i++) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(scale), scales[i][0], scales[i][1]);
        if (ABS(g_ascii_strtod(scales[i][0], NULL) - now) < 0.04) active = scales[i][0];
    }
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(scale), active);
    g_signal_connect(scale, "changed", G_CALLBACK(scale_changed), NULL);
    fg_row(writing, "Move checked items to the bottom",
           "In checklists and to-do lists. Alt+Up and Alt+Down reorder items; Ctrl+Shift+N starts a to-do list.",
           bound_switch("sort-checked"));
    fg_row(writing, "Text size", "Ctrl+Plus and Ctrl+Minus change it in Notes too.", scale);

    agent_groups(body, agent);
    GtkWidget *storage = fg_group(body, "Storage");
    g_autofree char *where = g_strdup_printf("Each note is a Markdown file in %s. Folders are subfolders, and "
                                             "Recently Deleted keeps notes for 30 days.", dir);
    fg_row(storage, "Notes folder", where, link_button("Show in Files", G_CALLBACK(show_folder)));
}
