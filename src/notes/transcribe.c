/* Live transcription of calls: what the call app plays (a browser with Meet or Teams, Zoom, Discord…) and,
 * optionally, your microphone, written into a note as it is said.
 *
 * Both sides go through PipeWire's PulseAudio server: the call side is recorded from the call app's own playback
 * stream (parecord --monitor-stream), or from everything this computer plays when no single call app is playing.
 * Each side has its own recognizer (Stillo Agent's Vosk), so the note can say who spoke: "Me" or the call.
 *
 * Telling speakers apart: with Vosk's speaker model, each phrase from the call side carries a voice fingerprint.
 * Phrases are grouped by voice into "Speaker 1", "Speaker 2"… Naming one in the window ("Speaker 2" is Lena)
 * renames their lines and, if wanted, remembers the voice (voices.c), so Lena is named in later calls too.
 * Short phrases carry too little voice to tell apart: they go to whoever just spoke, or to "Speaker ?".
 *
 * While it runs, a small window stays on top with a red dot and the time: it is the recording indicator and
 * cannot be hidden, only stopped. The note is saved every few seconds, so a crash keeps what was said. When the
 * call ends, Stillo Agent can add a summary, the decisions and the action items. */
#include "notes.h"
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

typedef struct Call Call;

/* Someone on the call, as far as their voice tells. */
typedef struct {
    char *label;            /* "Speaker 2", or a name */
    char *voice_id;         /* the remembered voice, when named or recognized */
    double v[VOICE_DIM];    /* the voice so far */
    double weight;          /* speech frames behind v */
    gboolean named;
} Speaker;

/* A line of the window: who and what they said. */
typedef struct {
    Speaker *speaker; /* NULL: fixed */
    const char *fixed; /* "Me" or "Call" */
    GString *text;
} Line;

typedef struct {
    Call *call;
    const char *who;   /* "Me" or "Call" */
    GSubprocess *proc;
    char *target;      /* parecord arguments in use */
    char *partial;
} Side;

struct Call {
    GtkApplication *app;
    GtkWidget *window, *view, *time_label, *dot, *source_label, *partial_label, *pause, *stop, *hint;
    Note *note;
    Side me, them;
    gint64 started, paused_at, paused_total;
    guint tick, scan, save_id;
    gboolean paused, stopping, with_mic;
    gint64 last_at;
    char *app_name; /* the call app heard, for the note's line */
    char *head;     /* the note's first lines; the note is made with the first words */
    const void *last_key; /* who spoke last: a Speaker, or the "Me"/"Call" string */
    GPtrArray *speakers, *voices, *lines;
    Speaker *unknown;
    int numbered;
    char *spk_dir;   /* the speaker model, when telling speakers apart */
    GtkWidget *chips;
    int refining;    /* phrases with Whisper; the call ends when they are back */
};

static Call *running;

gboolean transcribe_running(void) { return running != NULL; }

void transcribe_flush(void) {
    if (running && running->note) store_save(running->note);
}

/* ---------------------------------------------------------------- which stream is the call */

/* Apps people take calls in. Their playback stream is the other side of the call. */
static const char *const call_apps[] = {"chrome", "chromium", "google-chrome", "firefox", "firefox-esr", "librewolf",
                                         "brave", "msedge", "microsoft-edge", "vivaldi", "opera", "epiphany", "zoom",
                                         "teams", "teams-for-linux", "discord", "webcord", "vesktop", "slack",
                                         "signal-desktop", "element-desktop", "skypeforlinux", "jitsi-meet", NULL};

static gboolean is_call_app(const char *binary, const char *name) {
    g_autofree char *low = name ? g_ascii_strdown(name, -1) : NULL;
    for (int i = 0; call_apps[i]; i++) {
        if (binary && g_ascii_strcasecmp(binary, call_apps[i]) == 0) return TRUE;
        if (low && strstr(low, call_apps[i])) return TRUE;
    }
    return FALSE;
}

/* parecord arguments for the call side, and a name for it: the call app's own stream when it plays exactly one,
 * else everything this computer plays (two apps, or an app with several streams, or none yet). */
static char *call_target(char **app_name) {
    g_autofree char *out = NULL;
    const char *argv[] = {"pactl", "-f", "json", "list", "sink-inputs", NULL};
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL,
                 NULL, NULL);
    g_autoptr(JsonParser) p = json_parser_new();
    int streams = 0;
    gboolean one_app = TRUE;
    gint64 index = -1;
    g_autofree char *found_name = NULL;
    if (out && json_parser_load_from_data(p, out, -1, NULL) && JSON_NODE_HOLDS_ARRAY(json_parser_get_root(p))) {
        JsonArray *list = json_node_get_array(json_parser_get_root(p));
        for (guint i = 0; i < json_array_get_length(list); i++) {
            JsonObject *s = json_array_get_object_element(list, i);
            JsonObject *props = s && json_object_has_member(s, "properties") ? json_object_get_object_member(s, "properties") : NULL;
            if (!props) continue;
            const char *binary = json_object_get_string_member_with_default(props, "application.process.binary", NULL);
            const char *name = json_object_get_string_member_with_default(props, "application.name", NULL);
            if (!is_call_app(binary, name)) continue;
            if (streams && g_strcmp0(found_name, name) != 0) one_app = FALSE;
            streams++;
            index = json_object_get_int_member_with_default(s, "index", -1);
            g_free(found_name);
            found_name = g_strdup(name ? name : binary);
        }
    }
    if (app_name) *app_name = g_strdup(streams && one_app && found_name ? found_name : "this computer’s sound");
    if (streams == 1 && index >= 0) return g_strdup_printf("--monitor-stream=%" G_GINT64_FORMAT, index);
    return g_strdup("--device=@DEFAULT_MONITOR@");
}

/* ---------------------------------------------------------------- the note */

static gint64 elapsed(Call *c) {
    gint64 now = c->paused ? c->paused_at : g_get_monotonic_time();
    return (now - c->started - c->paused_total) / G_USEC_PER_SEC;
}

static gboolean save_now(gpointer data) {
    Call *c = data;
    c->save_id = 0;
    if (c->note) store_save(c->note);
    return G_SOURCE_REMOVE;
}

static const char *line_who(Line *l) { return l->speaker ? l->speaker->label : l->fixed; }

static void view_line(Call *c, Line *l) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(c->view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    if (gtk_text_buffer_get_char_count(b)) gtk_text_buffer_insert(b, &end, "\n", -1);
    g_autofree char *head = g_strdup_printf("%s  ", line_who(l));
    gtk_text_buffer_insert_with_tags_by_name(b, &end, head, -1, l->fixed && g_str_equal(l->fixed, "Me") ? "me" : "them", NULL);
    gtk_text_buffer_insert(b, &end, l->text->str, -1);
}

static void view_rebuild(Call *c) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(c->view));
    gtk_text_buffer_set_text(b, "", -1);
    for (guint i = 0; i < c->lines->len; i++) view_line(c, c->lines->pdata[i]);
}

static void line_free(gpointer p) {
    Line *l = p;
    g_string_free(l->text, TRUE);
    g_free(l);
}

static void speaker_free(gpointer p) {
    Speaker *sp = p;
    g_free(sp->label);
    g_free(sp->voice_id);
    g_free(sp);
}

static void unit(double *v) {
    double n = 0;
    for (int k = 0; k < VOICE_DIM; k++) n += v[k] * v[k];
    n = sqrt(n);
    if (n > 0)
        for (int k = 0; k < VOICE_DIM; k++) v[k] /= n;
}

/* Blends a phrase's fingerprint into a voice; old voices move slowly. */
static void blend(double *v, double *weight, const double *add, double frames) {
    double w = MIN(*weight, 4000);
    for (int k = 0; k < VOICE_DIM; k++) v[k] = (v[k] * w + add[k] * frames) / (w + frames);
    unit(v);
    *weight += frames;
}

static void speakers_changed(Call *c);

/* A whole phrase needs about 2 seconds of speech before its fingerprint says much about the voice. */
#define SURE_FRAMES 180
#define SAME_SPEAKER 0.68
#define KNOWN_VOICE 0.72

static gboolean voice_taken(Call *c, const char *id) {
    for (guint i = 0; i < c->speakers->len; i++)
        if (g_strcmp0(((Speaker *)c->speakers->pdata[i])->voice_id, id) == 0) return TRUE;
    return FALSE;
}

static Voice *known_voice(Call *c, const double *v) {
    Voice *best = NULL;
    double best_sim = KNOWN_VOICE;
    for (guint i = 0; c->voices && i < c->voices->len; i++) {
        Voice *voice = c->voices->pdata[i];
        double sim = voices_similarity(v, voice->v);
        if (sim >= best_sim && !voice_taken(c, voice->id)) {
            best = voice;
            best_sim = sim;
        }
    }
    return best;
}

static void rename_lines(Call *c, const char *old, const char *new) {
    if (c->note) {
        g_autofree char *from = g_strdup_printf(" %s:**", old), *to = g_strdup_printf(" %s:**", new);
        GString *t = g_string_new(c->note->text);
        g_string_replace(t, from, to, 0);
        store_set_text(c->note, t->str);
        g_string_free(t, TRUE);
        store_save(c->note);
    }
}

static void speaker_adopt(Call *c, Speaker *sp, Voice *voice) {
    g_autofree char *old = g_strdup(sp->label);
    g_free(sp->label);
    sp->label = g_strdup(voice->name);
    g_free(sp->voice_id);
    sp->voice_id = g_strdup(voice->id);
    sp->named = TRUE;
    rename_lines(c, old, sp->label);
    view_rebuild(c);
    speakers_changed(c);
}

/* Who on the call said a phrase, from its fingerprint; NULL when there is none (no speaker model). */
static Speaker *who_spoke(Call *c, JsonObject *o, gint64 now) {
    JsonArray *vec = o && json_object_has_member(o, "spk") ? json_object_get_array_member(o, "spk") : NULL;
    if (!vec || json_array_get_length(vec) != VOICE_DIM) return NULL;
    double v[VOICE_DIM];
    for (int k = 0; k < VOICE_DIM; k++) v[k] = json_array_get_double_element(vec, k);
    unit(v);
    double frames = json_object_get_int_member_with_default(o, "spk_frames", 0);
    Speaker *best = NULL;
    double best_sim = -1;
    for (guint i = 0; i < c->speakers->len; i++) {
        Speaker *sp = c->speakers->pdata[i];
        double sim = voices_similarity(v, sp->v);
        if (sim > best_sim) {
            best = sp;
            best_sim = sim;
        }
    }
    if (frames < SURE_FRAMES) {
        if (best && best_sim >= SAME_SPEAKER - 0.08) return best;
        Speaker *last = (Speaker *)c->last_key;
        for (guint i = 0; i < c->speakers->len; i++)
            if (c->speakers->pdata[i] == last && now - c->last_at <= 8) return last;
        if (!c->unknown) {
            c->unknown = g_new0(Speaker, 1);
            c->unknown->label = g_strdup("Speaker ?");
        }
        return c->unknown;
    }
    if (best && best_sim >= SAME_SPEAKER) {
        blend(best->v, &best->weight, v, frames);
        if (!best->named && best->weight >= 2 * SURE_FRAMES) {
            Voice *voice = known_voice(c, best->v);
            if (voice) speaker_adopt(c, best, voice);
        }
        return best;
    }
    Speaker *sp = g_new0(Speaker, 1);
    memcpy(sp->v, v, sizeof v);
    sp->weight = frames;
    Voice *voice = known_voice(c, v);
    if (voice) {
        sp->label = g_strdup(voice->name);
        sp->voice_id = g_strdup(voice->id);
        sp->named = TRUE;
    } else
        sp->label = g_strdup_printf("Speaker %d", ++c->numbered);
    g_ptr_array_add(c->speakers, sp);
    speakers_changed(c);
    return sp;
}

static void view_append(Call *c, const char *who, const char *text, gboolean new_line) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(c->view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    if (new_line) {
        if (gtk_text_buffer_get_char_count(b)) gtk_text_buffer_insert(b, &end, "\n", -1);
        g_autofree char *head = g_strdup_printf("%s  ", who);
        gtk_text_buffer_insert_with_tags_by_name(b, &end, head, -1, g_str_equal(who, "Me") ? "me" : "them", NULL);
    } else
        gtk_text_buffer_insert(b, &end, " ", -1);
    gtk_text_buffer_insert(b, &end, text, -1);
    GtkTextMark *mark = gtk_text_buffer_get_insert(b);
    gtk_text_buffer_get_end_iter(b, &end);
    gtk_text_buffer_place_cursor(b, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(c->view), mark);
}

/* A finished phrase: a new line when the speaker changes or after a pause, else it continues the line. */
static void add_phrase(Call *c, Speaker *speaker, const char *fixed, const char *text) {
    if (!text || !*text) return;
    const char *who = speaker ? speaker->label : fixed;
    const void *key = speaker ? (const void *)speaker : (const void *)fixed;
    if (!c->note) {
        if (c->last_key) return; /* the note was deleted mid-call: stay out of the way */
        g_autofree char *folder = notes_prefs ? g_settings_get_string(notes_prefs, "quick-folder") : g_strdup("");
        c->note = store_new(folder, c->head);
    }
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    gboolean new_line = c->last_key != key || now - c->last_at > 20 || !c->lines->len;
    GString *t = g_string_new(c->note->text);
    if (new_line) {
        g_autoptr(GDateTime) dt = g_date_time_new_now_local();
        g_autofree char *hm = g_date_time_format(dt, "%H:%M");
        g_string_append_printf(t, "\n\n**%s %s:** %s", hm, who, text);
    } else
        g_string_append_printf(t, " %s", text);
    store_set_text(c->note, t->str);
    g_string_free(t, TRUE);
    if (new_line) {
        Line *l = g_new0(Line, 1);
        l->speaker = speaker;
        l->fixed = fixed;
        l->text = g_string_new(text);
        g_ptr_array_add(c->lines, l);
    } else
        g_string_append_printf(((Line *)c->lines->pdata[c->lines->len - 1])->text, " %s", text);
    view_append(c, who, text, new_line);
    c->last_key = key;
    c->last_at = now;
    if (!c->save_id) c->save_id = g_timeout_add_seconds(3, save_now, c);
}

static void show_partial(Call *c) {
    g_autofree char *line = NULL;
    if (c->them.partial && *c->them.partial) line = g_strdup_printf("Call: %s", c->them.partial);
    else if (c->me.partial && *c->me.partial) line = g_strdup_printf("Me: %s", c->me.partial);
    gtk_label_set_text(GTK_LABEL(c->partial_label), line ? line : "");
}

/* ---------------------------------------------------------------- recognizers */

static void side_start(Side *s);
static void finish(Call *c);

/* ---------------------------------------------------------------- Whisper's version of a phrase */

typedef struct {
    Call *call;
    Line *line;
    char *words; /* Vosk's */
} Fix;

static void replace_last(GString *in, const char *from, const char *to) {
    const char *at = g_strrstr(in->str, from);
    if (!at) return;
    gssize pos = at - in->str;
    g_string_erase(in, pos, (gssize)strlen(from));
    g_string_insert(in, pos, to);
}

static void refined(const char *text, gpointer data) {
    Fix *f = data;
    Call *c = running == f->call ? f->call : NULL;
    if (c) {
        c->refining--;
        gboolean alive = FALSE;
        for (guint i = 0; i < c->lines->len; i++)
            if (c->lines->pdata[i] == f->line) alive = TRUE;
        if (text && *text && alive) {
            /* a phrase that continues a line goes on in lower case, unless Whisper means a name or "I" */
            replace_last(f->line->text, f->words, text);
            if (c->note) {
                GString *t = g_string_new(c->note->text);
                replace_last(t, f->words, text);
                store_set_text(c->note, t->str);
                g_string_free(t, TRUE);
                if (!c->save_id) c->save_id = g_timeout_add_seconds(3, save_now, c);
            }
            view_rebuild(c);
        }
        if (c->stopping && !c->me.proc && !c->them.proc && !c->refining) finish(c);
    }
    g_free(f->words);
    g_free(f);
}

static void refine_phrase(Call *c, Line *line, const char *words, const char *audio) {
    Fix *f = g_new0(Fix, 1);
    f->call = c;
    f->line = line;
    f->words = g_strdup(words);
    c->refining++;
    /* no prompt: the line holds Vosk's lower-case words, and Whisper would copy their style */
    whisper_refine(audio, NULL, refined, f);
}

static void side_line(GObject *source, GAsyncResult *result, gpointer data) {
    GDataInputStream *in = G_DATA_INPUT_STREAM(source);
    GSubprocess *proc = g_object_get_data(G_OBJECT(in), "proc");
    Side *s = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(in, result, NULL, NULL);
    Call *c = running;
    gboolean mine = c && (s == &c->me || s == &c->them) && s->proc == proc;
    if (!line) {
        g_object_unref(in);
        if (mine) {
            g_clear_object(&s->proc);
            g_clear_pointer(&s->partial, g_free);
            show_partial(c);
            if (c->stopping && !c->me.proc && !c->them.proc && !c->refining) finish(c);
        }
        return;
    }
    if (running && (s == &running->me || s == &running->them)) {
        g_autoptr(JsonParser) p = json_parser_new();
        JsonNode *root = json_parser_load_from_data(p, line, -1, NULL) ? json_parser_get_root(p) : NULL;
        JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
        if (o && json_object_has_member(o, "partial")) {
            g_free(s->partial);
            s->partial = g_strdup(json_object_get_string_member(o, "partial"));
            show_partial(running);
        } else if (o && json_object_has_member(o, "text")) {
            g_clear_pointer(&s->partial, g_free);
            Speaker *sp = s == &running->them ? who_spoke(running, o, g_get_real_time() / G_USEC_PER_SEC) : NULL;
            const char *text = json_object_get_string_member(o, "text");
            add_phrase(running, sp, s->who, text);
            const char *audio = json_object_get_string_member_with_default(o, "audio", NULL);
            if (audio && running->lines->len) refine_phrase(running, running->lines->pdata[running->lines->len - 1], text, audio);
            show_partial(running);
        }
    }
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, side_line, s);
}

static void side_start(Side *s) {
    g_autofree char *cmd = voice_pipeline(s->target, s == &s->call->them ? s->call->spk_dir : NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                 G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    if (whisper_ready()) {
        g_autofree char *dir = whisper_audio_dir();
        g_subprocess_launcher_setenv(l, "STILLO_VOSK_AUDIO_DIR", dir, TRUE);
        whisper_warm();
    }
    s->proc = g_subprocess_launcher_spawn(l, &error, "bash", "-c", cmd, NULL);
    if (!s->proc) {
        g_warning("Could not start transcription: %s", error->message);
        return;
    }
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(s->proc));
    g_object_set_data_full(G_OBJECT(in), "proc", g_object_ref(s->proc), g_object_unref);
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, side_line, s);
}

/* SIGINT ends parecord; the recognizer then prints its last words and exits. */
static void side_stop(Side *s) {
    if (!s->proc) return;
    const char *id = g_subprocess_get_identifier(s->proc);
    if (id) {
        g_autofree char *cmd = g_strdup_printf("pkill -INT -P %s parecord", id);
        g_spawn_command_line_async(cmd, NULL);
    }
}

static void update_source(Call *c) {
    g_autofree char *text = c->with_mic ? g_strdup_printf("Listening to %s and your microphone", c->app_name)
                                        : g_strdup_printf("Listening to %s", c->app_name);
    gtk_label_set_text(GTK_LABEL(c->source_label), text);
}

/* The call app may open a new stream (or close it) mid-call: follow it. */
static gboolean rescan(gpointer data) {
    Call *c = data;
    if (c->paused || c->stopping) return G_SOURCE_CONTINUE;
    g_autofree char *name = NULL;
    g_autofree char *target = call_target(&name);
    if (g_strcmp0(target, c->them.target) != 0 || !c->them.proc) {
        /* the old recognizer finishes on its own; its last words still arrive */
        if (c->them.proc) {
            side_stop(&c->them);
            g_clear_object(&c->them.proc);
        }
        g_free(c->them.target);
        c->them.target = g_steal_pointer(&target);
        g_free(c->app_name);
        c->app_name = g_steal_pointer(&name);
        side_start(&c->them);
        update_source(c);
    }
    return G_SOURCE_CONTINUE;
}

/* ---------------------------------------------------------------- after the call */

static const char *summary_prompt =
    "You turn a call transcript into notes. The transcript has lines like \"**14:05 Me:** …\" (the person taking "
    "notes) and lines from the others on the call, marked with a name, \"Speaker 2\", \"Speaker ?\" (unsure who) or "
    "\"Call\" (anyone). Speech recognition made mistakes: read through them. Answer in the language of the transcript, in Markdown, with exactly these parts:\n"
    "## Summary\n3 to 6 short bullet points.\n## Decisions\nBullet points, or \"- None\".\n## Action items\nA "
    "checklist (\"- [ ] …\"), with who does it when the transcript says so, or \"- [ ] None\".\n"
    "Nothing else: no preface, no closing remark.";

typedef struct {
    char *note_id;
    GWeakRef window;
} Summary;

static void summarized(const char *text, const char *error, gpointer data) {
    Summary *s = data;
    GtkWidget *window = g_weak_ref_get(&s->window);
    GtkWidget *toast = window ? notes_window_toast(window) : NULL;
    Note *n = store_find(s->note_id);
    if (n && text && *text) {
        /* after the title and the "Transcribed …" line, before the transcript */
        const char *body = n->text;
        const char *second = strchr(body, '\n');
        const char *third = second ? strchr(second + 1, '\n') : NULL;
        size_t head = third ? (size_t)(third - body) : strlen(body);
        g_autofree char *clean = g_strstrip(g_strdup(text));
        if (g_str_has_prefix(clean, "```")) { /* some models fence their answer */
            char *nl = strchr(clean, '\n');
            char *end = g_strrstr(clean, "```");
            if (nl && end > nl) {
                *end = '\0';
                char *inner = g_strstrip(g_strdup(nl + 1));
                g_free(clean);
                clean = inner;
            }
        }
        g_autofree char *updated = g_strdup_printf("%.*s\n\n%s\n\n## Transcript%s", (int)head, body, clean, body + head);
        store_set_text(n, updated);
        store_save(n);
        if (toast) toast_show(toast, "Summary and action items added", FALSE, NULL, NULL, NULL);
    } else if (toast)
        toast_show(toast, error ? error : "Stillo Agent had nothing to add", FALSE, NULL, NULL, NULL);
    if (window) g_object_unref(window);
    g_weak_ref_clear(&s->window);
    g_free(s->note_id);
    g_free(s);
}

static void finish(Call *c) {
    running = NULL;
    if (c->tick) g_source_remove(c->tick);
    if (c->scan) g_source_remove(c->scan);
    if (c->save_id) g_source_remove(c->save_id);
    g_free(c->me.target); g_free(c->them.target); g_free(c->me.partial); g_free(c->them.partial);
    g_free(c->app_name);
    g_free(c->head);
    g_free(c->spk_dir);
    store_unlisten(c);
    /* named voices learn from this call */
    gboolean learned = FALSE;
    for (guint i = 0; c->voices && i < c->speakers->len; i++) {
        Speaker *sp = c->speakers->pdata[i];
        for (guint j = 0; sp->voice_id && j < c->voices->len; j++) {
            Voice *v = c->voices->pdata[j];
            if (g_strcmp0(v->id, sp->voice_id) != 0) continue;
            blend(v->v, &v->weight, sp->v, MIN(sp->weight, 1500));
            learned = TRUE;
        }
    }
    if (learned) voices_save(c->voices);
    g_ptr_array_unref(c->lines);
    g_ptr_array_unref(c->speakers);
    if (c->voices) g_ptr_array_unref(c->voices);
    if (c->unknown) speaker_free(c->unknown);
    Note *n = c->note;
    gboolean said = n && n->text && strstr(n->text, ":** ") != NULL;
    GtkWidget *window = NULL;
    if (n && said) {
        store_save(n);
        window = notes_window_main(c->app);
        notes_window_open_note(window, n->id);
        gtk_window_present(GTK_WINDOW(window));
        gboolean summary = agent_installed() && (!notes_prefs || g_settings_get_boolean(notes_prefs, "call-summary"));
        if (summary) {
            toast_show(notes_window_toast(window), "Summarizing the call…", TRUE, NULL, NULL, NULL);
            Summary *s = g_new0(Summary, 1);
            s->note_id = g_strdup(n->id);
            g_weak_ref_init(&s->window, window);
            agent_complete(summary_prompt, n->text, NULL, summarized, s);
        }
    } else if (n)
        store_delete(n); /* nothing was said: no empty transcript left behind */
    if (c->window) gtk_widget_destroy(c->window);
    g_application_release(G_APPLICATION(c->app));
    g_free(c);
}

/* ---------------------------------------------------------------- naming speakers */

typedef struct {
    Speaker *speaker;
    GtkWidget *entry, *remember, *popover;
} Naming;

static void name_save(GtkWidget *w, Naming *nm) {
    (void)w;
    Call *c = running;
    if (!c) return;
    Speaker *sp = nm->speaker;
    g_autofree char *name = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(nm->entry))));
    if (!*name || g_str_equal(name, sp->label) || strchr(name, '*') || strchr(name, ':')) {
        gtk_widget_destroy(nm->popover);
        return;
    }
    g_autofree char *old = g_strdup(sp->label);
    g_free(sp->label);
    sp->label = g_strdup(name);
    sp->named = TRUE;
    rename_lines(c, old, name);
    gboolean remember = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(nm->remember));
    if (remember && sp != c->unknown) {
        if (!c->voices) c->voices = voices_load();
        Voice *voice = NULL;
        for (guint i = 0; sp->voice_id && i < c->voices->len; i++)
            if (g_strcmp0(((Voice *)c->voices->pdata[i])->id, sp->voice_id) == 0) voice = c->voices->pdata[i];
        if (!voice) {
            voice = g_new0(Voice, 1);
            g_autofree char *uuid = g_uuid_string_random();
            voice->id = g_strdup_printf("v-%.8s", uuid);
            memcpy(voice->v, sp->v, sizeof voice->v);
            voice->weight = sp->weight;
            g_ptr_array_add(c->voices, voice);
            g_free(sp->voice_id);
            sp->voice_id = g_strdup(voice->id);
        }
        g_free(voice->name);
        voice->name = g_strdup(name);
        voices_save(c->voices);
        if (c->note) {
            /* the note keeps which voice each name was, for later */
            g_autofree char *was = note_meta(c->note, "speakers");
            g_autofree char *now = was && *was ? g_strdup_printf("%s, %s=%s", was, name, voice->id)
                                               : g_strdup_printf("%s=%s", name, voice->id);
            note_set_meta(c->note, "speakers", now);
            store_save(c->note);
        }
    }
    view_rebuild(c);
    speakers_changed(c);
    gtk_widget_destroy(nm->popover);
}

static void chip_clicked(GtkButton *button, Speaker *sp) {
    Naming *nm = g_new0(Naming, 1);
    nm->speaker = sp;
    nm->popover = gtk_popover_new(GTK_WIDGET(button));
    g_object_set_data_full(G_OBJECT(nm->popover), "naming", nm, g_free);
    gtk_style_context_add_class(gtk_widget_get_style_context(nm->popover), "nt-name-popover");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *title = gtk_label_new(sp == running->unknown ? "Name these lines" : "Who is this?");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "nt-name-title");
    nm->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(nm->entry), "Name");
    if (sp->named) gtk_entry_set_text(GTK_ENTRY(nm->entry), sp->label);
    gtk_entry_set_width_chars(GTK_ENTRY(nm->entry), 22);
    g_signal_connect(nm->entry, "activate", G_CALLBACK(name_save), nm);
    nm->remember = gtk_check_button_new_with_label("Recognize this voice in later calls");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(nm->remember), sp != running->unknown);
    gtk_widget_set_sensitive(nm->remember, sp != running->unknown);
    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_style_context_add_class(gtk_widget_get_style_context(save), "nt-pill");
    gtk_style_context_add_class(gtk_widget_get_style_context(save), "nt-pill-accent");
    gtk_widget_set_halign(save, GTK_ALIGN_END);
    g_signal_connect(save, "clicked", G_CALLBACK(name_save), nm);
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), nm->entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), nm->remember, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), save, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(nm->popover), box);
    gtk_widget_show_all(box);
    g_signal_connect(nm->popover, "closed", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_popover_popup(GTK_POPOVER(nm->popover));
    gtk_widget_grab_focus(nm->entry);
}

static void add_chip(Call *c, Speaker *sp) {
    GtkWidget *b = gtk_button_new_with_label(sp->label);
    gtk_widget_set_tooltip_text(b, sp->named ? "Change the name" : "Give this voice a name");
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-chip");
    if (sp->named) gtk_style_context_add_class(gtk_widget_get_style_context(b), "named");
    g_signal_connect(b, "clicked", G_CALLBACK(chip_clicked), sp);
    gtk_container_add(GTK_CONTAINER(c->chips), b);
}

/* The row of voices heard so far: click one to name it. */
static void speakers_changed(Call *c) {
    if (!c->chips) return;
    GList *kids = gtk_container_get_children(GTK_CONTAINER(c->chips));
    for (GList *l = kids; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(kids);
    for (guint i = 0; i < c->speakers->len; i++) add_chip(c, c->speakers->pdata[i]);
    gboolean unknown_used = FALSE;
    for (guint i = 0; c->unknown && i < c->lines->len; i++)
        if (((Line *)c->lines->pdata[i])->speaker == c->unknown) unknown_used = TRUE;
    if (unknown_used) add_chip(c, c->unknown);
    kids = gtk_container_get_children(GTK_CONTAINER(c->chips));
    for (GList *l = kids; l; l = l->next) gtk_widget_show_all(l->data);
    gtk_widget_set_visible(c->chips, kids != NULL);
    g_list_free(kids);
}

/* ---------------------------------------------------------------- the indicator window */

static void stop_clicked(GtkButton *b, Call *c) {
    (void)b;
    if (c->stopping) return;
    c->stopping = TRUE;
    gtk_widget_set_sensitive(c->stop, FALSE);
    gtk_widget_set_sensitive(c->pause, FALSE);
    gtk_label_set_text(GTK_LABEL(c->time_label), "Finishing…");
    gtk_style_context_remove_class(gtk_widget_get_style_context(c->dot), "live");
    if (!c->me.proc && !c->them.proc && !c->refining) {
        finish(c);
        return;
    }
    side_stop(&c->me);
    side_stop(&c->them);
}

static void pause_clicked(GtkButton *b, Call *c) {
    (void)b;
    c->paused = !c->paused;
    GtkStyleContext *dot = gtk_widget_get_style_context(c->dot);
    if (c->paused) {
        c->paused_at = g_get_monotonic_time();
        side_stop(&c->me);
        side_stop(&c->them);
        gtk_style_context_remove_class(dot, "live");
        gtk_button_set_label(GTK_BUTTON(c->pause), "Resume");
        gtk_label_set_text(GTK_LABEL(c->time_label), "Paused");
    } else {
        c->paused_total += g_get_monotonic_time() - c->paused_at;
        if (c->with_mic && !c->me.proc) side_start(&c->me);
        if (!c->them.proc) side_start(&c->them);
        gtk_style_context_add_class(dot, "live");
        gtk_button_set_label(GTK_BUTTON(c->pause), "Pause");
    }
}

static gboolean tick(gpointer data) {
    Call *c = data;
    if (c->paused || c->stopping) return G_SOURCE_CONTINUE;
    gint64 t = elapsed(c);
    g_autofree char *text = t >= 3600 ? g_strdup_printf("Transcribing · %" G_GINT64_FORMAT ":%02d:%02d", t / 3600, (int)(t / 60 % 60), (int)(t % 60))
                                      : g_strdup_printf("Transcribing · %02d:%02d", (int)(t / 60), (int)(t % 60));
    gtk_label_set_text(GTK_LABEL(c->time_label), text);
    return G_SOURCE_CONTINUE;
}

static gboolean window_delete(GtkWidget *w, GdkEvent *e, Call *c) {
    (void)w; (void)e;
    stop_clicked(NULL, c); /* closing the indicator stops the transcription: it never runs out of sight */
    return TRUE;
}

static void store_event(StoreEvent e, Note *n, gpointer data) {
    Call *c = data;
    if (e == STORE_NOTE_REMOVED && n == c->note) c->note = NULL;
}

static GtkWidget *build_window(Call *c) {
    GtkWidget *win = gtk_application_window_new(c->app);
    GtkWindow *window = GTK_WINDOW(win);
    gtk_window_set_title(window, "Call Transcript");
    gtk_window_set_default_size(window, 420, 360);
    gtk_window_set_keep_above(window, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(win), "stillo-notes");
    gtk_style_context_add_class(gtk_widget_get_style_context(win), "nt-call");

    GtkWidget *bar = gtk_header_bar_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "nt-bar");
    GtkWidget *title = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    c->dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(c->dot, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->dot), "nt-rec-dot");
    gtk_style_context_add_class(gtk_widget_get_style_context(c->dot), "live");
    if (notes_animations()) gtk_style_context_add_class(gtk_widget_get_style_context(c->dot), "pulse");
    c->time_label = gtk_label_new("Starting…");
    gtk_style_context_add_class(gtk_widget_get_style_context(c->time_label), "nt-rec-time");
    gtk_box_pack_start(GTK_BOX(title), c->dot, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(title), c->time_label, FALSE, FALSE, 0);
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(bar), title);
    c->stop = gtk_button_new_with_label("Stop");
    gtk_style_context_add_class(gtk_widget_get_style_context(c->stop), "nt-pill");
    gtk_style_context_add_class(gtk_widget_get_style_context(c->stop), "nt-pill-stop");
    gtk_widget_set_valign(c->stop, GTK_ALIGN_CENTER);
    g_signal_connect(c->stop, "clicked", G_CALLBACK(stop_clicked), c);
    c->pause = gtk_button_new_with_label("Pause");
    gtk_style_context_add_class(gtk_widget_get_style_context(c->pause), "nt-pill");
    gtk_widget_set_valign(c->pause, GTK_ALIGN_CENTER);
    g_signal_connect(c->pause, "clicked", G_CALLBACK(pause_clicked), c);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), c->stop);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), c->pause);
    gtk_widget_show_all(bar);
    gtk_window_set_titlebar(window, bar);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    c->source_label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(c->source_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(c->source_label), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->source_label), "nt-call-source");
    gtk_box_pack_start(GTK_BOX(box), c->source_label, FALSE, FALSE, 0);
    c->chips = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(c->chips), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(c->chips), 12);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(c->chips), 3);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(c->chips), 6);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(c->chips), 6);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(c->chips), FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->chips), "nt-chips");
    gtk_widget_set_no_show_all(c->chips, TRUE);
    gtk_box_pack_start(GTK_BOX(box), c->chips, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    c->view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(c->view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(c->view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(c->view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_pixels_above_lines(GTK_TEXT_VIEW(c->view), 6);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(c->view), 16);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(c->view), 16);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(c->view), 6);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(c->view), 10);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->view), "nt-call-view");
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(c->view));
    GdkRGBA accent;
    gdk_rgba_parse(&accent, notes_dark() ? "#0a84ff" : "#007aff");
    gtk_text_buffer_create_tag(b, "me", "weight", PANGO_WEIGHT_BOLD, "foreground-rgba", &accent, NULL);
    gtk_text_buffer_create_tag(b, "them", "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), c->view);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    c->partial_label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(c->partial_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(c->partial_label), PANGO_ELLIPSIZE_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->partial_label), "nt-call-partial");
    gtk_box_pack_start(GTK_BOX(box), c->partial_label, FALSE, FALSE, 0);
    c->hint = gtk_label_new("Let everyone on the call know it is being transcribed. Headphones keep your microphone "
                            "from picking up the call twice.");
    gtk_label_set_line_wrap(GTK_LABEL(c->hint), TRUE);
    gtk_label_set_xalign(GTK_LABEL(c->hint), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->hint), "nt-call-hint");
    gtk_box_pack_start(GTK_BOX(box), c->hint, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win), box);
    gtk_widget_show_all(box);
    g_signal_connect(win, "delete-event", G_CALLBACK(window_delete), c);
    return win;
}

/* ---------------------------------------------------------------- starting */

static void model_fetched(gboolean ok, gpointer data) {
    (void)data;
    Call *c = running;
    if (!c) return;
    gtk_label_set_text(GTK_LABEL(c->hint), ok ? "Speakers are told apart from now on. Click a speaker to name them."
                                              : "Speakers can’t be told apart: the speaker model could not be downloaded.");
    if (!ok || c->stopping) return;
    c->spk_dir = voices_model_dir();
    if (c->them.proc && !c->paused) { /* restart the call side with fingerprints; its last words still arrive */
        side_stop(&c->them);
        g_clear_object(&c->them.proc);
        side_start(&c->them);
    }
}

static void begin(Call *c) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *when = g_date_time_format(now, "%e %B %Y, %H:%M");
    c->them.target = call_target(&c->app_name);
    c->head = g_strdup_printf("Call on %s\n_Transcribed by Stillo Notes from %s%s._", g_strstrip(when), c->app_name,
                              c->with_mic ? " and your microphone" : "");
    store_listen(store_event, c);
    gboolean speakers = (!notes_prefs || g_settings_get_boolean(notes_prefs, "call-speakers")) && voice_helper_has_speakers();
    if (speakers) {
        c->spk_dir = voices_model_dir();
        c->voices = voices_load();
        if (!c->spk_dir) {
            gtk_label_set_text(GTK_LABEL(c->hint), "Getting ready to tell speakers apart (a 13 MB download, once)…");
            voices_fetch_model(model_fetched, NULL);
        }
    }
    if (c->with_mic) {
        c->me.target = g_strdup("--device=@DEFAULT_SOURCE@");
        side_start(&c->me);
    }
    side_start(&c->them);
    update_source(c);
    c->started = g_get_monotonic_time();
    c->tick = g_timeout_add_seconds(1, tick, c);
    c->scan = g_timeout_add_seconds(4, rescan, c);
    tick(c);
}

static void setup_progress(const char *status, double fraction, gboolean done, gpointer data) {
    Call *c = data;
    if (running != c) return;
    gtk_label_set_text(GTK_LABEL(c->time_label), fraction < 0 ? "Could not set up" : "Setting up speech recognition…");
    gtk_label_set_text(GTK_LABEL(c->source_label), status);
    if (done && fraction >= 0 && voice_state() == VOICE_READY) begin(c);
}

void transcribe_start(GtkApplication *app) {
    if (running) {
        gtk_window_present(GTK_WINDOW(running->window));
        return;
    }
    VoiceState state = voice_state();
    if (state == VOICE_NO_AGENT) {
        GtkWidget *w = notes_window_main(app);
        gtk_window_present(GTK_WINDOW(w));
        toast_show(notes_window_toast(w), "Transcribing calls uses Stillo Agent’s speech recognition. Install stillo-agent.",
                   FALSE, NULL, NULL, NULL);
        return;
    }
    Call *c = running = g_new0(Call, 1);
    c->app = app;
    g_application_hold(G_APPLICATION(app));
    c->me.call = c->them.call = c;
    c->speakers = g_ptr_array_new_with_free_func(speaker_free);
    c->lines = g_ptr_array_new_with_free_func(line_free);
    c->me.who = "Me";
    c->them.who = "Call";
    c->with_mic = !notes_prefs || g_settings_get_boolean(notes_prefs, "call-mic");
    c->window = build_window(c);
    gtk_window_present(GTK_WINDOW(c->window));
    if (state == VOICE_NEEDS_SETUP) voice_setup(setup_progress, c);
    else begin(c);
}
