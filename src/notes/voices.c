/* Voices people named in a call transcript, so Notes recognizes them in later calls.
 *
 * A voice is a fingerprint (an x-vector from Vosk's speaker model, averaged over everything the person said)
 * with a name and a stable id. They stay on this computer, in ~/.local/share/stillo/notes-voices.json (0600),
 * never in the notes folder and never in Notion. Settings > Notes lists them and deletes them.
 *
 * The speaker model (vosk-model-spk-0.4, about 13 MB) sits beside Stillo Agent's speech model and is
 * downloaded the first time a call is transcribed with "Tell speakers apart" on. */
#include "notes.h"
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

#define SPK_MODEL "vosk-model-spk-0.4"
#define SPK_SHA256 "a74d8f51144484813e16af689bb0f916b7a111e2347f467c4933c1166097b5a7"

static char *voices_path(void) { return g_build_filename(g_get_user_data_dir(), "stillo", "notes-voices.json", NULL); }

static void voice_free(gpointer p) {
    Voice *v = p;
    g_free(v->id);
    g_free(v->name);
    g_free(v);
}

GPtrArray *voices_load(void) {
    GPtrArray *list = g_ptr_array_new_with_free_func(voice_free);
    g_autofree char *path = voices_path();
    g_autoptr(JsonParser) p = json_parser_new();
    if (!json_parser_load_from_file(p, path, NULL) || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) return list;
    JsonObject *root = json_node_get_object(json_parser_get_root(p));
    JsonArray *arr = json_object_has_member(root, "voices") ? json_object_get_array_member(root, "voices") : NULL;
    for (guint i = 0; arr && i < json_array_get_length(arr); i++) {
        JsonObject *o = json_array_get_object_element(arr, i);
        JsonArray *vec = o && json_object_has_member(o, "vector") ? json_object_get_array_member(o, "vector") : NULL;
        if (!vec || json_array_get_length(vec) != VOICE_DIM) continue;
        Voice *v = g_new0(Voice, 1);
        v->id = g_strdup(json_object_get_string_member_with_default(o, "id", ""));
        v->name = g_strdup(json_object_get_string_member_with_default(o, "name", ""));
        v->weight = json_object_get_double_member_with_default(o, "weight", 300);
        for (int k = 0; k < VOICE_DIM; k++) v->v[k] = json_array_get_double_element(vec, k);
        if (*v->id && *v->name) g_ptr_array_add(list, v);
        else voice_free(v);
    }
    return list;
}

void voices_save(GPtrArray *voices) {
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "voices");
    json_builder_begin_array(b);
    for (guint i = 0; i < voices->len; i++) {
        Voice *v = voices->pdata[i];
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");
        json_builder_add_string_value(b, v->id);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, v->name);
        json_builder_set_member_name(b, "weight");
        json_builder_add_double_value(b, v->weight);
        json_builder_set_member_name(b, "vector");
        json_builder_begin_array(b);
        for (int k = 0; k < VOICE_DIM; k++) json_builder_add_double_value(b, round(v->v[k] * 1e6) / 1e6);
        json_builder_end_array(b);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    json_builder_end_object(b);
    g_autoptr(JsonGenerator) gen = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    g_autofree char *text = json_generator_to_data(gen, NULL);
    json_node_unref(root);
    g_autofree char *path = voices_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) e = NULL;
    if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &e))
        g_warning("Could not save the voices: %s", e->message);
}

double voices_similarity(const double *a, const double *b) {
    double ab = 0, aa = 0, bb = 0;
    for (int k = 0; k < VOICE_DIM; k++) {
        ab += a[k] * b[k];
        aa += a[k] * a[k];
        bb += b[k] * b[k];
    }
    return aa > 0 && bb > 0 ? ab / sqrt(aa * bb) : 0;
}

/* ---------------------------------------------------------------- the speaker model */

char *voices_model_dir(void) {
    const char *dev = g_getenv("STILLO_NOTES_SPEAKER_MODEL");
    if (dev && g_file_test(dev, G_FILE_TEST_IS_DIR)) return g_strdup(dev);
    g_autofree char *vosk = voice_vosk_dir();
    char *dir = g_build_filename(vosk, SPK_MODEL, NULL);
    g_autofree char *raw = g_build_filename(dir, "final.ext.raw", NULL);
    if (g_file_test(raw, G_FILE_TEST_EXISTS)) return dir;
    g_free(dir);
    return NULL;
}

typedef struct {
    void (*done)(gboolean, gpointer);
    gpointer data;
} Fetch;

static GSubprocess *fetching;

static void fetched(GObject *source, GAsyncResult *result, gpointer data) {
    Fetch *f = data;
    g_autoptr(GError) e = NULL;
    gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &e);
    if (!ok) g_warning("Could not download the speaker model: %s", e->message);
    g_clear_object(&fetching);
    g_autofree char *dir = voices_model_dir();
    f->done(ok && dir != NULL, f->data);
    g_free(f);
}

/* Downloads the model from alphacephei.com (where the agent gets its speech model) and checks it. */
void voices_fetch_model(void (*done)(gboolean ok, gpointer data), gpointer data) {
    if (fetching) {
        done(FALSE, data);
        return;
    }
    g_autofree char *vosk = voice_vosk_dir();
    const char *url = g_getenv("STILLO_NOTES_SPEAKER_MODEL_URL");
    g_autofree char *script = g_strdup_printf(
        "set -e; cd \"$1\"; rm -f spk.zip.part; curl -fsSL --retry 3 -o spk.zip.part %s; "
        "echo '" SPK_SHA256 "  spk.zip.part' | sha256sum -c --quiet; "
        "venv/bin/python3 -I -m zipfile -e spk.zip.part .; rm -f spk.zip.part",
        url ? url : "https://alphacephei.com/vosk/models/" SPK_MODEL ".zip");
    g_autoptr(GError) e = NULL;
    fetching = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &e, "bash", "-c",
                                script, "fetch", vosk, NULL);
    if (!fetching) {
        g_warning("Could not download the speaker model: %s", e->message);
        done(FALSE, data);
        return;
    }
    Fetch *f = g_new0(Fetch, 1);
    f->done = done;
    f->data = data;
    g_subprocess_wait_check_async(fetching, NULL, fetched, f);
}
