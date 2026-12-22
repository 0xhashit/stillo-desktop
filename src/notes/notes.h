/* Stillo Notes: notes kept as Markdown files, a three-pane window, quick notes, dictation and agent actions. */
#pragma once
#include <gtk/gtk.h>

/* ---- notes on disk (store.c) ----
 * Each note is one Markdown file with a short front matter block (id, created, modified, pinned). Folders are
 * subfolders of the notes folder; deleted notes go to .trash and are removed after 30 days. */
typedef struct {
    char *id, *path;
    char *folder;    /* "" for the top level ("Notes") */
    char *text;      /* the Markdown, without the front matter */
    char *title, *snippet;
    gint64 created, modified; /* seconds since the epoch */
    gboolean pinned, trashed;
    char *extra;     /* front matter lines this version does not know, kept as they were */
} Note;

typedef enum { STORE_NOTE_ADDED, STORE_NOTE_CHANGED, STORE_NOTE_REMOVED, STORE_FOLDERS_CHANGED } StoreEvent;
typedef void (*StoreListener)(StoreEvent event, Note *note, gpointer data);

void store_init(void);
const char *store_dir(void);
GPtrArray *store_notes(void);   /* Note*, owned by the store */
GPtrArray *store_folders(void); /* folder names, sorted; owned by the store */
Note *store_find(const char *id);
Note *store_new(const char *folder, const char *text);
void store_set_text(Note *note, const char *text); /* updates title, snippet and modified; does not save */
gboolean store_save(Note *note);
void store_set_pinned(Note *note, gboolean pinned);
void store_move(Note *note, const char *folder);
void store_trash(Note *note);
void store_restore(Note *note);
void store_delete(Note *note); /* for good */
void store_empty_trash(void);
gboolean store_folder_add(const char *name, GError **error);
gboolean store_folder_rename(const char *from, const char *to, GError **error);
void store_folder_delete(const char *name); /* its notes go to Recently Deleted */
void store_listen(StoreListener fn, gpointer data);
void store_unlisten(gpointer data);
char *note_title_of(const char *text);
/* Front matter lines this app adds for sync ("notion: <page id>"); note_set_meta(…, NULL) removes one. Not saved. */
char *note_meta(Note *note, const char *key);
void note_set_meta(Note *note, const char *key, const char *value);
char *note_snippet_of(const char *text);

/* ---- the Markdown editor (editor.c) ---- */
GtkWidget *editor_new(void);                     /* a GtkTextView with live styling, lists, checklists and undo */
void editor_set_text(GtkWidget *view, const char *text); /* resets undo */
char *editor_get_text(GtkWidget *view);
void editor_set_highlight(GtkWidget *view, const char *query);
void editor_set_date(GtkWidget *view, const char *line);
void editor_set_placeholder(GtkWidget *view, const char *text); /* shown while the note is empty */
void editor_set_scale(GtkWidget *view, double scale);
typedef enum { LINE_TITLE, LINE_HEADING, LINE_SUBHEADING, LINE_BODY, LINE_BULLET, LINE_NUMBERED, LINE_CHECK, LINE_QUOTE, LINE_CODE } LineStyle;
void editor_line_style(GtkWidget *view, LineStyle style);
void editor_toggle_check_list(GtkWidget *view);
void editor_set_sort_checked(gboolean on); /* checked items move to the bottom of their list */
void editor_cursor_to_end(GtkWidget *view);
void editor_wrap(GtkWidget *view, const char *marker); /* ** for bold, * italic, ~~ strike, ` code */
void editor_undo(GtkWidget *view);
void editor_redo(GtkWidget *view);
void editor_begin_action(GtkWidget *view); /* group programmatic edits into one undo step */
void editor_end_action(GtkWidget *view);
/* Dictation: shows not-yet-final words at the cursor, then replaces them with the final text. */
void editor_dictation_partial(GtkWidget *view, const char *text);
void editor_dictation_final(GtkWidget *view, const char *text);
/* Like editor_dictation_final, but the words stay marked until editor_dictation_settle gives the better version
 * (or NULL to keep them). The handle is valid until settled. */
gpointer editor_dictation_pending(GtkWidget *view, const char *text);
void editor_dictation_settle(GtkWidget *view, gpointer handle, const char *better);
char *editor_text_before_cursor(GtkWidget *view, int max_chars);
void editor_dictation_end(GtkWidget *view);

/* ---- dictation with the agent's Vosk setup (voice.c) ---- */
typedef enum { VOICE_NO_AGENT, VOICE_NEEDS_SETUP, VOICE_READY } VoiceState;
VoiceState voice_state(void);
/* text NULL + final: stopped; audio: the phrase's sound as a WAV file, for Whisper, when it is on (else NULL) */
typedef void (*VoiceText)(const char *text, gboolean final, const char *audio, gpointer data);
gboolean voice_listening(void);
void voice_start(VoiceText cb, gpointer data);
void voice_stop(void);
char *voice_pipeline(const char *parecord_args, const char *speaker_model); /* parecord into the recognizer */
char *voice_vosk_dir(void);               /* Stillo Agent's Vosk folder */
gboolean voice_helper_has_speakers(void); /* the recognizer can print voice fingerprints */

/* ---- punctuation and capitals with Whisper (whisper.c) ---- */
typedef struct {
    const char *id, *file, *label;
    int megabytes;
    const char *sha256;
} WhisperModel;
extern const WhisperModel whisper_models[];
typedef void (*WhisperText)(const char *text, gpointer data); /* NULL: keep Vosk's words */
typedef void (*WhisperProgress)(double fraction, gboolean done, const char *error, gpointer data);
gboolean whisper_installed(void);    /* whisper-server is there */
gboolean whisper_ready(void);        /* installed, a model chosen and downloaded */
char *whisper_dir(void);
char *whisper_model_path(const char *id);
char *whisper_audio_dir(void);
void whisper_warm(void);
void whisper_refine(const char *wav, const char *prompt, WhisperText cb, gpointer data);
gboolean whisper_fetching(void);
void whisper_fetch(const char *id, WhisperProgress progress, gpointer data);

/* ---- voices people gave a name to, for call transcripts (voices.c) ---- */
#define VOICE_DIM 128
typedef struct {
    char *id, *name;
    double v[VOICE_DIM]; /* unit length */
    double weight;       /* speech frames behind it */
} Voice;
GPtrArray *voices_load(void); /* of Voice */
void voices_save(GPtrArray *voices);
double voices_similarity(const double *a, const double *b);
char *voices_model_dir(void); /* the speaker model when it is downloaded, else NULL */
void voices_fetch_model(void (*done)(gboolean ok, gpointer data), gpointer data);
/* Asks Stillo Agent to download Vosk and its model. progress(status, fraction 0..1 or -1 on failure, done). */
void voice_setup(void (*progress)(const char *status, double fraction, gboolean done, gpointer data), gpointer data);

/* ---- actions by Stillo Agent (agent.c) ---- */
gboolean agent_installed(void);
typedef void (*AgentReply)(const char *text, const char *error, gpointer data);
void agent_complete(const char *system, const char *text, GCancellable *cancel, AgentReply cb, gpointer data);

/* ---- Notion through its hosted MCP server (notion.c) ---- */
typedef struct _JsonNode JsonNode;
typedef struct _JsonObject JsonObject;
typedef struct NotionPage {
    char *id, *title, *url, *when, *content; /* content: Markdown, from notion_fetch only */
    GPtrArray *children;                      /* NotionPage*, child pages, from notion_fetch only */
} NotionPage;
typedef void (*NotionDone)(gboolean ok, const char *error, gpointer data);
typedef void (*NotionResult)(JsonNode *result, const char *text, const char *error, gpointer data);
typedef void (*NotionPages)(GPtrArray *pages, const char *error, gpointer data);
typedef void (*NotionPageDone)(NotionPage *page, const char *error, gpointer data); /* page is freed after */
gboolean notion_signed_in(void);
void notion_sign_in(NotionDone done, gpointer data); /* registers, opens the browser, waits for the answer */
void notion_sign_out(void);
char *notion_get(const char *group, const char *key); /* notion.ini: account name, sync page ids */
void notion_set(const char *group, const char *key, const char *value);
void notion_tool(const char *name, JsonObject *args, NotionResult cb, gpointer data);
JsonObject *notion_args(const char *tool, JsonObject *args);
gboolean notion_has_tool(const char *tool);
gboolean notion_busy(void);
char *notion_page_id(const char *id_or_url);
void notion_page_free(NotionPage *page);
void notion_search(const char *query, NotionPages cb, gpointer data); /* empty query: recent pages */
void notion_fetch(const char *id, NotionPageDone cb, gpointer data);
void notion_create(const char *parent, const char *title, const char *content, NotionPageDone cb, gpointer data);
void notion_update(const char *id, const char *title, const char *content, NotionDone cb, gpointer data);
void notion_trash(const char *id, gboolean trash, NotionDone cb, gpointer data);
void notion_move(const char *id, const char *parent, NotionDone cb, gpointer data);

/* ---- keeping notes in step with Notion (sync.c) ---- */
typedef enum { SYNC_OFF, SYNC_IDLE, SYNC_BUSY, SYNC_ERROR, SYNC_SIGNED_OUT } SyncState;
void sync_init(void);
void sync_now(void);
SyncState sync_state(const char **message, gint64 *last);
void sync_listen(GCallback changed, gpointer data); /* changed(gpointer data) on every state change */
void sync_unlisten(gpointer data);
Note *sync_note_for_page(const char *page_id); /* the note linked to a Notion page */
Note *sync_save_page_as_note(NotionPage *page, const char *folder, gboolean keep_linked); /* from the Notion browser */

/* ---- tools shared by both windows (actions.c) ---- */
GtkWidget *format_button_new(GtkWidget *editor);
GtkWidget *agent_button_new(GtkWidget *editor, GtkWidget *toast);
void dictation_toggle(GtkWidget *editor, GtkWidget *toast, GtkWidget *mic_button);
void actions_run(GtkWidget *editor, GtkWidget *toast, int act);
void actions_cancel(GtkWidget *editor);

/* ---- live transcription of calls (transcribe.c) ---- */
void transcribe_start(GtkApplication *app);
gboolean transcribe_running(void);
void transcribe_flush(void); /* writes the transcript so far */

/* ---- the windows (window.c, quick.c) ---- */
GtkWidget *notes_window_new(GtkApplication *app);
void notes_window_open_note(GtkWidget *window, const char *id);
void notes_window_new_note(GtkWidget *window);
void notes_window_search(GtkWidget *window, const char *query);
void notes_window_new_todo(GtkWidget *window);
gboolean note_has_open_items(const Note *n);
GtkWidget *notes_window_toast(GtkWidget *window);
GtkWidget *notes_window_main(GtkApplication *app); /* the notes window, made when there is none */
GtkWidget *quick_note_new(GtkApplication *app, const char *text);
GtkWidget *quick_todo_new(GtkApplication *app);

/* ---- the app (main.c) ---- */
extern GSettings *notes_prefs;
gboolean notes_dark(void);
void notes_accent(GdkRGBA *color);
gboolean notes_animations(void);
/* A small pill at the bottom of a window for quiet feedback ("Summary added"), with an optional button. */
GtkWidget *toast_new(void);
void toast_show(GtkWidget *toast, const char *text, gboolean busy, const char *button, GCallback clicked, gpointer data);
void toast_show_live(GtkWidget *toast, const char *text, const char *button, GCallback clicked, gpointer data);
void toast_hide(GtkWidget *toast);
char *notes_format_date(gint64 when, gboolean long_form);
