/* Dictation with Stillo Agent's offline speech recognizer (Vosk).
 *
 * Notes does not ship its own recognizer. When stillo-agent is installed, its private Vosk environment in
 * ~/.local/share/stillo/agent/vosk and its helper (/usr/lib/stillo/stillo-agent-vosk) are reused: the microphone
 * (parecord, 16 kHz mono) feeds the helper, which prints {"partial": …} and {"text": …} lines. When Vosk is not
 * set up yet, Notes asks the agent over D-Bus to download it, the same as Settings > Agent > Voice input does. */
#include "notes.h"
#include <json-glib/json-glib.h>
#include <string.h>

#ifndef STILLO_LIBEXEC
#define STILLO_LIBEXEC "/usr/lib/stillo"
#endif

char *voice_vosk_dir(void) { return g_build_filename(g_get_user_data_dir(), "stillo", "agent", "vosk", NULL); }

static char *vosk_dir(void) { return g_build_filename(g_get_user_data_dir(), "stillo", "agent", "vosk", NULL); }

static char *model_name(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup(src, "org.stillo.agent", TRUE) : NULL;
    char *m = NULL;
    if (schema && g_settings_schema_has_key(schema, "voice-model")) {
        g_autoptr(GSettings) s = g_settings_new_full(schema, NULL, NULL);
        m = g_settings_get_string(s, "voice-model");
    }
    if (!m || !*m) {
        g_free(m);
        m = g_strdup("vosk-model-small-en-us-0.15");
    }
    return m;
}

static char *helper_path(void);

/* Whether the installed recognizer can print voice fingerprints (a newer stillo-agent). */
gboolean voice_helper_has_speakers(void) {
    g_autofree char *helper = helper_path(), *code = NULL;
    return g_file_get_contents(helper, &code, NULL, NULL) && strstr(code, "SetSpkModel") != NULL;
}

static char *helper_path(void) {
    const char *dev = g_getenv("STILLO_NOTES_VOSK_HELPER");
    if (dev && g_file_test(dev, G_FILE_TEST_EXISTS)) return g_strdup(dev);
    return g_build_filename(STILLO_LIBEXEC, "stillo-agent-vosk", NULL);
}

VoiceState voice_state(void) {
    if (!agent_installed()) return VOICE_NO_AGENT;
    g_autofree char *dir = vosk_dir(), *model = model_name(), *helper = helper_path();
    g_autofree char *py = g_build_filename(dir, "venv", "bin", "python3", NULL);
    g_autofree char *model_dir = g_build_filename(dir, model, NULL);
    if (!g_file_test(helper, G_FILE_TEST_EXISTS)) return VOICE_NO_AGENT;
    return g_file_test(py, G_FILE_TEST_IS_EXECUTABLE) && g_file_test(model_dir, G_FILE_TEST_IS_DIR) ? VOICE_READY
                                                                                                   : VOICE_NEEDS_SETUP;
}

/* ---------------------------------------------------------------- listening */

/* parecord (16 kHz mono) piped into the recognizer; extra: parecord's source arguments, already quoted;
 * spk: a speaker model directory, for voice fingerprints, or NULL. */
char *voice_pipeline(const char *extra, const char *spk) {
    g_autofree char *dir = vosk_dir(), *model = model_name(), *helper = helper_path();
    g_autofree char *py = g_build_filename(dir, "venv", "bin", "python3", NULL);
    g_autofree char *model_dir = g_build_filename(dir, model, NULL);
    g_autofree char *q_py = g_shell_quote(py), *q_helper = g_shell_quote(helper), *q_model = g_shell_quote(model_dir);
    g_autofree char *q_spk = spk ? g_shell_quote(spk) : g_strdup("");
    return g_strdup_printf("exec parecord --raw --rate=16000 --channels=1 --format=s16le --client-name='Stillo Notes' %s"
                           " | exec %s %s %s %s", extra ? extra : "", q_py, q_helper, q_model, q_spk);
}

static GSubprocess *listener;
static VoiceText on_text;
static gpointer on_data;

gboolean voice_listening(void) { return listener != NULL; }

static void read_line(GObject *source, GAsyncResult *result, gpointer data) {
    GDataInputStream *in = G_DATA_INPUT_STREAM(source);
    GSubprocess *proc = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(in, result, NULL, NULL);
    if (!line) {
        g_object_unref(in);
        if (proc == listener) {
            g_clear_object(&listener);
            if (on_text) on_text(NULL, TRUE, NULL, on_data);
        }
        g_object_unref(proc);
        return;
    }
    if (proc == listener && on_text) {
        g_autoptr(JsonParser) parser = json_parser_new();
        JsonNode *root = json_parser_load_from_data(parser, line, -1, NULL) ? json_parser_get_root(parser) : NULL;
        JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
        if (o && json_object_has_member(o, "partial"))
            on_text(json_object_get_string_member(o, "partial"), FALSE, NULL, on_data);
        else if (o && json_object_has_member(o, "text"))
            on_text(json_object_get_string_member(o, "text"), TRUE,
                    json_object_get_string_member_with_default(o, "audio", NULL), on_data);
    }
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line, proc);
}

void voice_start(VoiceText cb, gpointer data) {
    voice_stop();
    on_text = cb;
    on_data = data;
    g_autofree char *pipeline = voice_pipeline(NULL, NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                 G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    if (whisper_ready()) { /* Vosk keeps each phrase's sound for Whisper */
        g_autofree char *dir = whisper_audio_dir();
        g_subprocess_launcher_setenv(l, "STILLO_VOSK_AUDIO_DIR", dir, TRUE);
        whisper_warm();
    }
    listener = g_subprocess_launcher_spawn(l, &error, "bash", "-c", pipeline, NULL);
    if (!listener) {
        g_warning("Could not start dictation: %s", error->message);
        if (cb) cb(NULL, TRUE, NULL, data);
        return;
    }
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(listener));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line, g_object_ref(listener));
}

void voice_stop(void) {
    if (!listener) return;
    /* SIGINT ends parecord; the recognizer then prints the last words and exits, which ends the listening. */
    const char *id = g_subprocess_get_identifier(listener);
    if (id) {
        g_autofree char *cmd = g_strdup_printf("pkill -INT -P %s parecord", id);
        g_spawn_command_line_async(cmd, NULL);
    }
}

/* ---------------------------------------------------------------- setting up through the agent */

typedef struct {
    void (*progress)(const char *, double, gboolean, gpointer);
    gpointer data;
    guint signal;
    GDBusConnection *bus;
} Setup;

static void setup_finish(Setup *s) {
    if (s->signal) g_dbus_connection_signal_unsubscribe(s->bus, s->signal);
    g_object_unref(s->bus);
    g_free(s);
}

static void agent_changed(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)signal;
    Setup *s = data;
    const char *event = NULL;
    g_variant_get(params, "(&s)", &event);
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root = json_parser_load_from_data(parser, event, -1, NULL) ? json_parser_get_root(parser) : NULL;
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    if (!o || g_strcmp0(json_object_get_string_member_with_default(o, "type", ""), "voice_install") != 0) return;
    gboolean done = json_object_get_boolean_member_with_default(o, "done", FALSE);
    s->progress(json_object_get_string_member_with_default(o, "status", ""),
                json_object_get_double_member_with_default(o, "fraction", 0), done, s->data);
    if (done) setup_finish(s);
}

static void setup_called(GObject *source, GAsyncResult *result, gpointer data) {
    Setup *s = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply) {
        s->progress("Stillo Agent did not answer, so dictation could not be set up.", -1, TRUE, s->data);
        setup_finish(s);
    }
}

void voice_setup(void (*progress)(const char *, double, gboolean, gpointer), gpointer data) {
    g_autoptr(GError) error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus) {
        progress("Dictation could not be set up: no session bus.", -1, TRUE, data);
        return;
    }
    Setup *s = g_new0(Setup, 1);
    s->progress = progress;
    s->data = data;
    s->bus = bus;
    s->signal = g_dbus_connection_signal_subscribe(bus, NULL, "org.stillo.Agent.Settings", "Changed", "/org/stillo/Agent",
                                                   NULL, G_DBUS_SIGNAL_FLAGS_NONE, agent_changed, s, NULL);
    progress("Setting up dictation…", 0.02, FALSE, data);
    g_dbus_connection_call(bus, "org.stillo.Agent", "/org/stillo/Agent", "org.stillo.Agent.Settings", "Call",
                           g_variant_new("(s)", "{\"op\":\"voice_install\"}"), G_VARIANT_TYPE("(s)"),
                           G_DBUS_CALL_FLAGS_NONE, 60000, NULL, setup_called, s);
}
