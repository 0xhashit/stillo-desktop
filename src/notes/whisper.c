/* Punctuation and capitals for dictation and call transcripts, with Whisper (whisper.cpp), offline.
 *
 * Vosk still recognizes the words live, so they show up while someone speaks. When it finishes a phrase it also
 * saves the phrase's audio (STILLO_VOSK_AUDIO_DIR); Whisper reads that audio again and its version, with
 * punctuation and capitals, replaces the phrase. Without whisper-cpp or a model, Vosk's words stay as they are.
 *
 * whisper-server (from the whisper-cpp package) runs on 127.0.0.1 while dictation or a transcript needs it, with
 * the model loaded once, and stops two minutes after the last phrase. Models live beside the agent's speech
 * model, in ~/.local/share/stillo/agent/whisper, and are downloaded from Hugging Face and checked. */
#include "notes.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>

const WhisperModel whisper_models[] = {
    {"base", "ggml-base.bin", "Fast", 148, "60ed5bc3dd14eea856493d334349b405782ddcaf0028d4b5df4088345fba2efe"},
    {"small", "ggml-small-q5_1.bin", "Balanced", 190, "ae85e4a935d7a567bd102fe55afc16bb595bdb618e11b2fc7591bc08120411bb"},
    {"large-v3-turbo", "ggml-large-v3-turbo-q5_0.bin", "Best", 574,
     "394221709cd5ad1f40c46e6031ca61bce88931e6e088c188294c6d5a55ffa7e2"},
    {NULL, NULL, NULL, 0, NULL},
};

static const WhisperModel *model_by_id(const char *id) {
    for (int i = 0; id && whisper_models[i].id; i++)
        if (g_str_equal(whisper_models[i].id, id)) return &whisper_models[i];
    return NULL;
}

char *whisper_dir(void) { return g_build_filename(g_get_user_data_dir(), "stillo", "agent", "whisper", NULL); }

char *whisper_model_path(const char *id) {
    const WhisperModel *m = model_by_id(id);
    if (!m) return NULL;
    g_autofree char *dir = whisper_dir();
    return g_build_filename(dir, m->file, NULL);
}

static char *server_binary(void) {
    const char *dev = g_getenv("STILLO_NOTES_WHISPER_SERVER");
    if (dev && g_file_test(dev, G_FILE_TEST_IS_EXECUTABLE)) return g_strdup(dev);
    return g_find_program_in_path("whisper-server");
}

gboolean whisper_installed(void) {
    g_autofree char *bin = server_binary();
    return bin != NULL;
}

static char *chosen(void) { return notes_prefs ? g_settings_get_string(notes_prefs, "whisper-model") : g_strdup(""); }

gboolean whisper_ready(void) {
    g_autofree char *id = chosen(), *path = whisper_model_path(id);
    return whisper_installed() && path && g_file_test(path, G_FILE_TEST_EXISTS);
}

/* Where Vosk leaves phrase audio for Whisper: private, in the runtime folder. */
char *whisper_audio_dir(void) {
    char *dir = g_build_filename(g_get_user_runtime_dir(), "stillo-notes-phrases", NULL);
    g_mkdir_with_parents(dir, 0700);
    return dir;
}

/* The spoken language, from the agent's Vosk model name (vosk-model-small-de-0.15 → de), else Whisper guesses. */
static char *language(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = src ? g_settings_schema_source_lookup(src, "org.stillo.agent", TRUE) : NULL;
    g_autofree char *model = NULL;
    if (schema && g_settings_schema_has_key(schema, "voice-model")) {
        g_autoptr(GSettings) s = g_settings_new_full(schema, NULL, NULL);
        model = g_settings_get_string(s, "voice-model");
    }
    if (!model || !*model) return g_strdup("en");
    g_auto(GStrv) parts = g_strsplit(model, "-", -1);
    for (int i = 0; parts[i]; i++) {
        if (g_str_equal(parts[i], "model") || g_str_equal(parts[i], "small") || g_str_equal(parts[i], "vosk")) continue;
        if (strlen(parts[i]) == 2 && g_ascii_isalpha(parts[i][0]) && g_ascii_isalpha(parts[i][1]))
            return g_ascii_strdown(parts[i], -1);
    }
    return g_strdup("auto");
}

/* ---------------------------------------------------------------- the server */

typedef struct {
    char *wav, *prompt;
    WhisperText cb;
    gpointer data;
} Job;

static struct {
    GSubprocess *proc;
    char *model;
    int port;
    gboolean up, busy;
    GQueue jobs;
    SoupSession *http;
    guint idle_id, probe_id;
    int probes;
} srv;

static void job_done(Job *j, const char *text) {
    if (j->cb) j->cb(text, j->data);
    if (j->wav) g_unlink(j->wav);
    g_free(j->wav);
    g_free(j->prompt);
    g_free(j);
}

static void fail_all(void) {
    Job *j;
    while ((j = g_queue_pop_head(&srv.jobs))) job_done(j, NULL);
}

static void server_stop(void) {
    if (srv.proc) {
        g_subprocess_send_signal(srv.proc, SIGTERM);
        g_clear_object(&srv.proc);
    }
    if (srv.probe_id) g_source_remove(srv.probe_id);
    if (srv.idle_id) g_source_remove(srv.idle_id);
    srv.probe_id = srv.idle_id = 0;
    srv.up = srv.busy = FALSE;
    g_clear_pointer(&srv.model, g_free);
}

static gboolean idle_stop(gpointer unused) {
    (void)unused;
    srv.idle_id = 0;
    if (!srv.busy && g_queue_is_empty(&srv.jobs)) server_stop();
    return G_SOURCE_REMOVE;
}

static void run_next(void);

static void answered(GObject *source, GAsyncResult *result, gpointer data) {
    Job *j = data;
    g_autoptr(GError) e = NULL;
    g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &e);
    char *text = NULL;
    if (body) {
        g_autoptr(JsonParser) p = json_parser_new();
        gsize n;
        const char *raw = g_bytes_get_data(body, &n);
        if (json_parser_load_from_data(p, raw, n, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
            JsonObject *o = json_node_get_object(json_parser_get_root(p));
            text = g_strdup(json_object_get_string_member_with_default(o, "text", ""));
        }
    } else
        g_warning("Whisper did not answer: %s", e->message);
    if (text) {
        /* one line per segment: a phrase is one run of text */
        g_strdelimit(text, "\n\r", ' ');
        GString *one = g_string_new(NULL);
        for (const char *t = text; *t; t++)
            if (!(*t == ' ' && (one->len == 0 || one->str[one->len - 1] == ' '))) g_string_append_c(one, *t);
        g_free(text);
        text = g_string_free(one, FALSE);
        g_strstrip(text);
        /* Whisper's hallucinations on near silence */
        if (!*text || g_str_has_prefix(text, "[") || g_str_has_prefix(text, "(")) g_clear_pointer(&text, g_free);
    }
    g_debug("whisper: %s -> %s", j->wav, text ? text : "(nothing)");
    srv.busy = FALSE;
    job_done(j, text);
    g_free(text);
    run_next();
}

static void run_next(void) {
    if (!srv.up || srv.busy) return;
    Job *j = g_queue_pop_head(&srv.jobs);
    if (!j) {
        if (srv.idle_id) g_source_remove(srv.idle_id);
        srv.idle_id = g_timeout_add_seconds(120, idle_stop, NULL);
        return;
    }
    g_autofree char *wav = NULL;
    gsize len = 0;
    if (!g_file_get_contents(j->wav, &wav, &len, NULL)) {
        job_done(j, NULL);
        run_next();
        return;
    }
    SoupMultipart *form = soup_multipart_new(SOUP_FORM_MIME_TYPE_MULTIPART);
    g_autoptr(GBytes) bytes = g_bytes_new_take(g_steal_pointer(&wav), len);
    soup_multipart_append_form_file(form, "file", "phrase.wav", "audio/wav", bytes);
    soup_multipart_append_form_string(form, "response_format", "json");
    soup_multipart_append_form_string(form, "temperature", "0.0");
    if (j->prompt && *j->prompt) soup_multipart_append_form_string(form, "prompt", j->prompt);
    g_autofree char *url = g_strdup_printf("http://127.0.0.1:%d/inference", srv.port);
    SoupMessage *msg = soup_message_new_from_multipart(url, form);
    soup_multipart_free(form);
    srv.busy = TRUE;
    soup_session_send_and_read_async(srv.http, msg, G_PRIORITY_DEFAULT, NULL, answered, j);
    g_object_unref(msg);
}

static void probed(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);
    if (body && srv.proc) {
        srv.up = TRUE;
        run_next();
    }
}

static gboolean probe(gpointer unused) {
    (void)unused;
    if (!srv.proc || srv.up) {
        srv.probe_id = 0;
        return G_SOURCE_REMOVE;
    }
    if (++srv.probes > 240) { /* a minute */
        g_warning("Whisper did not start");
        srv.probe_id = 0;
        server_stop();
        fail_all();
        return G_SOURCE_REMOVE;
    }
    g_autofree char *url = g_strdup_printf("http://127.0.0.1:%d/", srv.port);
    SoupMessage *msg = soup_message_new("GET", url);
    soup_session_send_and_read_async(srv.http, msg, G_PRIORITY_DEFAULT, NULL, probed, NULL);
    g_object_unref(msg);
    return G_SOURCE_CONTINUE;
}

static void server_exited(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    if (G_SUBPROCESS(source) == srv.proc) { /* crashed or killed: whatever waits gets Vosk's words */
        g_clear_object(&srv.proc);
        server_stop();
        fail_all();
    }
    g_object_unref(source);
}

static void die_with_notes(gpointer unused) {
    (void)unused;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}

static int free_port(void) {
    g_autoptr(GSocket) s = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL);
    g_autoptr(GInetAddress) lo = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) any = g_inet_socket_address_new(lo, 0);
    if (!s || !g_socket_bind(s, any, FALSE, NULL)) return 0;
    g_autoptr(GSocketAddress) got = g_socket_get_local_address(s, NULL);
    return got ? g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(got)) : 0;
}

static gboolean server_start(void) {
    g_autofree char *id = chosen(), *path = whisper_model_path(id), *bin = server_binary();
    if (srv.proc && g_strcmp0(srv.model, path) == 0) return TRUE;
    server_stop();
    if (!bin || !path || !g_file_test(path, G_FILE_TEST_EXISTS)) return FALSE;
    srv.port = free_port();
    if (!srv.port) return FALSE;
    if (!srv.http) srv.http = soup_session_new_with_options("timeout", 120, NULL);
    g_autofree char *port = g_strdup_printf("%d", srv.port);
    g_autofree char *threads = g_strdup_printf("%d", CLAMP((int)g_get_num_processors() / 2, 2, 8));
    g_autofree char *lang = language();
    g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                                                 G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_set_child_setup(l, die_with_notes, NULL, NULL);
    g_autoptr(GError) e = NULL;
    srv.proc = g_subprocess_launcher_spawn(l, &e, bin, "-m", path, "--host", "127.0.0.1", "--port", port, "-t", threads,
                                           "-l", lang, NULL);
    if (!srv.proc) {
        g_warning("Could not start Whisper: %s", e->message);
        return FALSE;
    }
    srv.model = g_strdup(path);
    srv.probes = 0;
    g_subprocess_wait_async(srv.proc, NULL, server_exited, g_object_ref(srv.proc));
    srv.probe_id = g_timeout_add(250, probe, NULL);
    return TRUE;
}

/* Starts Whisper ahead of the first phrase: loading a model takes a few seconds. */
void whisper_warm(void) {
    if (whisper_ready()) server_start();
}

void whisper_refine(const char *wav, const char *prompt, WhisperText cb, gpointer data) {
    g_debug("whisper: phrase %s (ready %d)", wav, whisper_ready());
    Job *j = g_new0(Job, 1);
    j->wav = g_strdup(wav);
    j->prompt = g_strdup(prompt);
    j->cb = cb;
    j->data = data;
    if (!whisper_ready() || !server_start()) {
        job_done(j, NULL);
        return;
    }
    if (srv.idle_id) {
        g_source_remove(srv.idle_id);
        srv.idle_id = 0;
    }
    g_queue_push_tail(&srv.jobs, j);
    run_next();
}

/* ---------------------------------------------------------------- getting a model */

typedef struct {
    WhisperProgress progress;
    gpointer data;
    char *part;
    goffset size;
    guint timer;
} Fetch;

static GSubprocess *fetching;

static gboolean fetch_tick(gpointer data) {
    Fetch *f = data;
    g_autoptr(GFile) file = g_file_new_for_path(f->part);
    g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE, 0, NULL, NULL);
    if (info && f->size) f->progress(MIN(0.99, (double)g_file_info_get_size(info) / f->size), FALSE, NULL, f->data);
    return G_SOURCE_CONTINUE;
}

static void fetched(GObject *source, GAsyncResult *result, gpointer data) {
    Fetch *f = data;
    g_autoptr(GError) e = NULL;
    gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &e);
    g_clear_object(&fetching);
    g_source_remove(f->timer);
    f->progress(ok ? 1 : -1, TRUE, ok ? NULL : "The model could not be downloaded, or it did not check out.", f->data);
    g_free(f->part);
    g_free(f);
}

gboolean whisper_fetching(void) { return fetching != NULL; }

void whisper_fetch(const char *id, WhisperProgress progress, gpointer data) {
    const WhisperModel *m = model_by_id(id);
    if (!m || fetching) {
        progress(-1, TRUE, fetching ? "A model is already downloading." : "Unknown model.", data);
        return;
    }
    g_autofree char *dir = whisper_dir();
    g_mkdir_with_parents(dir, 0700);
    const char *base = g_getenv("STILLO_NOTES_WHISPER_URL");
    g_autofree char *url = g_strdup_printf("%s/%s", base ? base : "https://huggingface.co/ggerganov/whisper.cpp/resolve/main",
                                           m->file);
    g_autofree char *script = g_strdup_printf("set -e; cd \"$1\"; curl -fsSL --retry 3 -o \"$2.part\" \"$3\"; "
                                              "echo \"$4  $2.part\" | sha256sum -c --quiet; mv \"$2.part\" \"$2\"");
    g_autoptr(GError) e = NULL;
    fetching = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &e, "bash", "-c",
                                script, "fetch", dir, m->file, url, m->sha256, NULL);
    if (!fetching) {
        progress(-1, TRUE, e->message, data);
        return;
    }
    Fetch *f = g_new0(Fetch, 1);
    f->progress = progress;
    f->data = data;
    f->part = g_strdup_printf("%s/%s.part", dir, m->file);
    f->size = (goffset)m->megabytes * 1000 * 1000;
    f->timer = g_timeout_add(500, fetch_tick, f);
    g_subprocess_wait_check_async(fetching, NULL, fetched, f);
}
