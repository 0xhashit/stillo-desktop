/* Keeping notes in step with Notion.
 *
 * When "Keep notes in Notion" is on, every note has a page under a "Stillo Notes" page in the workspace, and every
 * folder a page of its own there. Edits go up a few seconds after typing stops; a full pass (also bringing down
 * edits and new pages made in Notion) runs at start, every ten minutes and from Sync Now.
 *
 * Each note remembers its page and two fingerprints in its front matter: of its own text and of the page's content
 * at the last sync. A side that changed since then wins; when both did, the note keeps its text and the Notion
 * version comes down as a separate note, so nothing is lost. Deleting a note moves its page to Notion's Trash, and
 * Recover brings it back. */
#include "notes.h"
#include <json-glib/json-glib.h>
#include <string.h>

#define PUSH_DELAY 4    /* seconds after the last edit */
#define PASS_EVERY 600  /* seconds between full passes */
#define ROOT_TITLE "Stillo Notes"

typedef struct Step Step;
struct Step {
    void (*run)(Step *step);
    char *note;   /* note id */
    char *folder;
    char *page;
    char *title;
};

static GQueue steps = G_QUEUE_INIT;
static Step *current;
static gboolean running, again, again_full, full_pass;
static guint push_timer, pass_timer;
static SyncState state = SYNC_OFF;
static char *message;
static gint64 last_sync;
static GHashTable *seen; /* page ids met while pulling */
static GArray *listeners;
typedef struct {
    GCallback fn;
    gpointer data;
} Listener;

static void next(void);
static void start_pass(gboolean full);

/* ---------------------------------------------------------------- state */

static void tell(void) {
    if (!listeners) return;
    g_autoptr(GArray) copy = g_array_copy(listeners);
    for (guint i = 0; i < copy->len; i++) {
        Listener *l = &g_array_index(copy, Listener, i);
        ((void (*)(gpointer))l->fn)(l->data);
    }
}

void sync_listen(GCallback fn, gpointer data) {
    if (!listeners) listeners = g_array_new(FALSE, FALSE, sizeof(Listener));
    Listener l = {fn, data};
    g_array_append_val(listeners, l);
}

void sync_unlisten(gpointer data) {
    for (guint i = listeners ? listeners->len : 0; i > 0; i--)
        if (g_array_index(listeners, Listener, i - 1).data == data) g_array_remove_index(listeners, i - 1);
}

static gboolean enabled(void) {
    return notes_prefs && g_settings_get_boolean(notes_prefs, "notion-sync") && notion_signed_in();
}

static void set_state(SyncState s, const char *msg) {
    state = s;
    g_free(message);
    message = g_strdup(msg);
    tell();
}

SyncState sync_state(const char **msg, gint64 *last) {
    if (msg) *msg = message;
    if (last) *last = last_sync;
    if (!notes_prefs || !g_settings_get_boolean(notes_prefs, "notion-sync")) return SYNC_OFF;
    if (!notion_signed_in()) return SYNC_SIGNED_OUT;
    return state == SYNC_OFF ? SYNC_IDLE : state;
}

/* ---------------------------------------------------------------- notes <-> pages */

static char *fingerprint(const char *text) {
    g_autofree char *t = g_strstrip(g_strdup(text ? text : ""));
    return g_compute_checksum_for_string(G_CHECKSUM_SHA1, t, -1);
}

/* The note's first line is the page title; the rest is the page content. */
static void split_note(const char *text, char **title, char **content) {
    const char *p = text ? text : "";
    while (*p == '\n' || *p == ' ') p++;
    size_t len = strcspn(p, "\n");
    *title = note_title_of(text);
    const char *rest = p + len;
    while (*rest == '\n') rest++;
    *content = g_strdup(rest);
}

static char *join_page(const char *title, const char *content) {
    return g_strdup_printf("%s\n%s", title && *title ? title : "Untitled", content ? content : "");
}

static char *page_fingerprint(NotionPage *p) {
    g_autofree char *text = join_page(p->title, p->content);
    return fingerprint(text);
}

Note *sync_note_for_page(const char *page) {
    GPtrArray *all = store_notes();
    for (guint i = 0; i < all->len; i++) {
        Note *n = all->pdata[i];
        g_autofree char *id = note_meta(n, "notion");
        if (id && g_str_equal(id, page)) return n;
    }
    return NULL;
}

/* ---------------------------------------------------------------- the step queue */

static void step_free(Step *s) {
    if (!s) return;
    g_free(s->note); g_free(s->folder); g_free(s->page); g_free(s->title);
    g_free(s);
}

static Step *step_new(void (*run)(Step *), const char *note, const char *folder, const char *page) {
    Step *s = g_new0(Step, 1);
    s->run = run;
    s->note = g_strdup(note);
    s->folder = g_strdup(folder);
    s->page = g_strdup(page);
    return s;
}

static void add(void (*run)(Step *), const char *note, const char *folder, const char *page) {
    g_queue_push_tail(&steps, step_new(run, note, folder, page));
}

static void add_first(void (*run)(Step *), const char *note, const char *folder, const char *page) {
    g_queue_push_head(&steps, step_new(run, note, folder, page));
}

static void abort_pass(const char *error) {
    g_queue_clear_full(&steps, (GDestroyNotify)step_free);
    g_clear_pointer(&current, step_free);
    running = FALSE;
    g_clear_pointer(&seen, g_hash_table_unref);
    g_autofree char *needs = notion_get("account", "needs-sign-in");
    if (needs || !notion_signed_in()) set_state(SYNC_SIGNED_OUT, "Sign in to Notion again in Settings > Notes.");
    else set_state(SYNC_ERROR, error);
}

static void finish_pass(void) {
    running = FALSE;
    g_clear_pointer(&seen, g_hash_table_unref);
    last_sync = g_get_real_time() / G_USEC_PER_SEC;
    set_state(SYNC_IDLE, NULL);
    if (again) {
        gboolean full = again_full;
        again = again_full = FALSE;
        start_pass(full);
    }
}

static void next(void) {
    g_clear_pointer(&current, step_free);
    current = g_queue_pop_head(&steps);
    if (!current) {
        finish_pass();
        return;
    }
    current->run(current);
}

/* ---------------------------------------------------------------- the pages sync owns */

static void root_made(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    if (!page) {
        abort_pass(error);
        return;
    }
    notion_set("sync", "root", page->id);
    next();
}

static void step_root(Step *s) {
    (void)s;
    g_autofree char *root = notion_get("sync", "root");
    if (root) {
        next();
        return;
    }
    notion_create(NULL, ROOT_TITLE, "Notes from Stillo Notes. Pages here stay in step with the app.", root_made, NULL);
}

static void folder_made(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    if (!page) {
        abort_pass(error);
        return;
    }
    notion_set("folders", current->folder, page->id);
    next();
}

/* Makes the folder's page under the root when it has none. */
static void step_folder(Step *s) {
    g_autofree char *have = notion_get("folders", s->folder);
    g_autofree char *root = notion_get("sync", "root");
    if (have || !root) {
        next();
        return;
    }
    notion_create(root, s->folder, "", folder_made, NULL);
}

static char *parent_for(const char *folder) {
    if (!folder || !*folder) return notion_get("sync", "root");
    return notion_get("folders", folder);
}

/* ---------------------------------------------------------------- pushing */

static void saved_remote(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    Note *n = store_find(current->note);
    if (!page) {
        abort_pass(error);
        return;
    }
    if (n) {
        g_autofree char *remote = page_fingerprint(page);
        note_set_meta(n, "notion-remote", remote);
        store_save(n);
    }
    next();
}

static void pushed(gboolean ok, const char *error, gpointer data) {
    (void)data;
    if (!ok) {
        abort_pass(error);
        return;
    }
    /* read back what Notion made of it, so its own formatting does not look like an edit later */
    notion_fetch(current->page, saved_remote, NULL);
}

static void created(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    if (!page) {
        abort_pass(error);
        return;
    }
    Note *n = store_find(current->note);
    g_free(current->page);
    current->page = g_strdup(page->id);
    if (n) {
        note_set_meta(n, "notion", page->id);
        note_set_meta(n, "notion-parent", current->folder);
        store_save(n);
    }
    pushed(TRUE, NULL, NULL);
}

static void moved(gboolean ok, const char *error, gpointer data) {
    (void)data;
    if (!ok) {
        abort_pass(error);
        return;
    }
    Note *n = store_find(current->note);
    if (n) {
        note_set_meta(n, "notion-parent", current->folder);
        store_save(n);
    }
    add_first(current->run, current->note, NULL, NULL); /* then the text, if it changed */
    next();
}

static void trashed(gboolean ok, const char *error, gpointer data) {
    (void)data;
    Note *n = store_find(current->note);
    if (!ok) {
        /* a page already gone from Notion: forget it rather than stop every sync */
        if (n && error && (strstr(error, "not found") || strstr(error, "Could not find") || strstr(error, "archived"))) {
            note_set_meta(n, "notion", NULL);
            note_set_meta(n, "notion-deleted", NULL);
            store_save(n);
            next();
            return;
        }
        abort_pass(error);
        return;
    }
    if (n) {
        note_set_meta(n, "notion-deleted", n->trashed ? "true" : NULL);
        store_save(n);
        if (!n->trashed) add_first(current->run, current->note, NULL, NULL);
    }
    next();
}

static void step_push(Step *s);

/* Keeps the Notion side of a page edited on both sides as a note of its own. */
static void keep_notion_copy(Note *n, NotionPage *page) {
    g_autofree char *title = g_strdup_printf("%s (from Notion)", page->title && *page->title ? page->title : "Untitled");
    g_autofree char *copy = join_page(title, page->content);
    Note *c = store_new(n->folder, copy);
    store_save(c);
}

static void checked_before_push(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    Note *n = store_find(current->note);
    if (!page || !n) {
        if (!page) abort_pass(error);
        else next();
        return;
    }
    g_autofree char *remote = page_fingerprint(page);
    g_autofree char *was = note_meta(n, "notion-remote");
    if (was && !g_str_equal(was, remote)) keep_notion_copy(n, page);
    g_autofree char *local = fingerprint(n->text);
    g_autofree char *title = NULL, *content = NULL;
    split_note(n->text, &title, &content);
    note_set_meta(n, "notion-local", local);
    store_save(n);
    notion_update(current->page, g_strcmp0(page->title, title) != 0 ? title : NULL, content, pushed, NULL);
}

static void step_push(Step *s) {
    Note *n = store_find(s->note);
    if (!n) {
        next();
        return;
    }
    g_autofree char *page = note_meta(n, "notion");
    g_autofree char *deleted = note_meta(n, "notion-deleted");
    if (n->trashed) {
        if (page && !deleted) {
            g_free(s->page);
            s->page = g_strdup(page);
            notion_trash(page, TRUE, trashed, NULL);
        } else
            next();
        return;
    }
    if (page && deleted) {
        g_free(s->page);
        s->page = g_strdup(page);
        notion_trash(page, FALSE, trashed, NULL);
        return;
    }
    g_autofree char *kept = g_strstrip(g_strdup(n->text ? n->text : ""));
    if (!*kept) { /* an empty note waits until something is written */
        next();
        return;
    }
    g_autofree char *parent = parent_for(n->folder);
    if (!parent) { /* its folder page first */
        add_first(step_push, n->id, NULL, NULL);
        add_first(step_folder, NULL, n->folder, NULL);
        next();
        return;
    }
    g_autofree char *at = note_meta(n, "notion-parent");
    g_free(s->folder);
    s->folder = g_strdup(parent);
    if (page && at && !g_str_equal(at, parent) && !g_str_equal(at, "elsewhere")) {
        g_free(s->page);
        s->page = g_strdup(page);
        notion_move(page, parent, moved, NULL);
        return;
    }
    g_autofree char *local = fingerprint(n->text);
    g_autofree char *synced = note_meta(n, "notion-local");
    if (page && synced && g_str_equal(local, synced)) {
        next();
        return;
    }
    if (!page) {
        g_autofree char *title = NULL, *content = NULL;
        split_note(n->text, &title, &content);
        note_set_meta(n, "notion-local", local);
        store_save(n);
        notion_create(parent, title, content, created, NULL);
        return;
    }
    /* Look at the page first: an edit made in Notion since the last sync must not be written over. */
    g_free(s->page);
    s->page = g_strdup(page);
    notion_fetch(page, checked_before_push, NULL);
}

/* ---------------------------------------------------------------- pulling */

static void pulled(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    if (!page) {
        Note *n = sync_note_for_page(current->page);
        if (n && error && (strstr(error, "not found") || strstr(error, "Could not find") || strstr(error, "archived"))) {
            /* the page was deleted in Notion: the note stays here, no longer linked */
            note_set_meta(n, "notion", NULL);
            note_set_meta(n, "notion-local", NULL);
            note_set_meta(n, "notion-remote", NULL);
            note_set_meta(n, "notion-parent", NULL);
            store_save(n);
            next();
            return;
        }
        abort_pass(error);
        return;
    }
    g_autofree char *remote = page_fingerprint(page);
    g_autofree char *text = join_page(page->title, page->content);
    Note *n = sync_note_for_page(current->page);
    if (!n) { /* a page made in Notion */
        n = store_new(current->folder, text);
        note_set_meta(n, "notion", current->page);
        g_autofree char *parent = parent_for(current->folder);
        note_set_meta(n, "notion-parent", parent);
        g_autofree char *local = fingerprint(n->text);
        note_set_meta(n, "notion-local", local);
        note_set_meta(n, "notion-remote", remote);
        store_save(n);
        next();
        return;
    }
    g_autofree char *was = note_meta(n, "notion-remote");
    if (was && g_str_equal(was, remote)) {
        next();
        return;
    }
    g_autofree char *local = fingerprint(n->text);
    g_autofree char *synced = note_meta(n, "notion-local");
    if (!synced || g_str_equal(local, synced) || n->trashed) {
        if (!n->trashed) {
            g_autofree char *now = fingerprint(text);
            note_set_meta(n, "notion-local", now);
            note_set_meta(n, "notion-remote", remote);
            store_set_text(n, text);
            store_save(n);
        }
    } else {
        /* edited on both sides: the Notion version becomes a note of its own */
        keep_notion_copy(n, page);
        note_set_meta(n, "notion-remote", remote);
        store_save(n);
        add_first(step_push, n->id, NULL, NULL); /* this side's text goes up again */
    }
    next();
}

static void step_pull_page(Step *s) {
    g_hash_table_add(seen, g_strdup(s->page));
    Note *n = sync_note_for_page(s->page);
    g_autofree char *deleted = n ? note_meta(n, "notion-deleted") : NULL;
    if (deleted) {
        next();
        return;
    }
    notion_fetch(s->page, pulled, NULL);
}

static void step_list(Step *s);

static void listed(NotionPage *page, const char *error, gpointer data) {
    (void)data;
    if (!page) {
        abort_pass(error);
        return;
    }
    const char *folder = current->folder; /* NULL: the root */
    GPtrArray *folders = store_folders();
    /* Run the children before what is already queued, in their order. */
    for (guint i = page->children ? page->children->len : 0; i > 0; i--) {
        NotionPage *child = page->children->pdata[i - 1];
        if (!folder) {
            /* a folder page we made, or a page whose title names a folder here */
            gboolean is_folder = FALSE;
            for (guint f = 0; f < folders->len; f++) {
                g_autofree char *fid = notion_get("folders", folders->pdata[f]);
                if (fid && g_str_equal(fid, child->id)) {
                    g_queue_push_head(&steps, step_new(step_list, NULL, folders->pdata[f], child->id));
                    is_folder = TRUE;
                    break;
                }
            }
            if (!is_folder) add_first(step_pull_page, NULL, "", child->id);
        } else
            add_first(step_pull_page, NULL, folder, child->id);
    }
    next();
}

static void step_list(Step *s) {
    /* s->page: the page to list; s->folder: NULL for the root, else the folder it stands for */
    if (s->page) g_hash_table_add(seen, g_strdup(s->page));
    notion_fetch(s->page, listed, NULL);
}

static void step_list_root(Step *s) {
    g_autofree char *root = notion_get("sync", "root");
    if (!root) {
        next();
        return;
    }
    g_free(s->page);
    s->page = g_strdup(root);
    s->run = step_list;
    step_list(s);
}

/* Linked notes whose pages did not turn up under the root: moved elsewhere in Notion, or deleted. */
static void step_missing(Step *s) {
    (void)s;
    GPtrArray *all = store_notes();
    for (guint i = 0; i < all->len; i++) {
        Note *n = all->pdata[i];
        if (n->trashed) continue;
        g_autofree char *page = note_meta(n, "notion");
        g_autofree char *deleted = note_meta(n, "notion-deleted");
        if (page && !deleted && !g_hash_table_contains(seen, page)) add(step_pull_page, n->id, n->folder, page);
    }
    next();
}

/* ---------------------------------------------------------------- passes */

static void start_pass(gboolean full) {
    if (!enabled()) {
        set_state(notion_signed_in() ? SYNC_OFF : SYNC_SIGNED_OUT, NULL);
        return;
    }
    if (running) {
        again = TRUE;
        again_full = again_full || full;
        return;
    }
    /* Another workspace than the notes were synced with: start over there, keeping every note. */
    g_autofree char *now_ws = notion_get("account", "workspace");
    g_autofree char *sync_ws = notion_get("sync", "workspace");
    if (now_ws && sync_ws && !g_str_equal(now_ws, sync_ws)) {
        GPtrArray *all = store_notes();
        for (guint i = 0; i < all->len; i++) {
            Note *n = all->pdata[i];
            g_autofree char *page = note_meta(n, "notion");
            if (!page) continue;
            for (const char *const *k = (const char *const[]){"notion", "notion-local", "notion-remote", "notion-parent",
                                                              "notion-deleted", NULL}; *k; k++)
                note_set_meta(n, *k, NULL);
            store_save(n);
        }
        notion_set("sync", "root", NULL);
        g_autoptr(GKeyFile) k = g_key_file_new();
        g_autofree char *path = g_build_filename(g_get_user_config_dir(), "stillo", "notes", "notion.ini", NULL);
        if (g_key_file_load_from_file(k, path, G_KEY_FILE_KEEP_COMMENTS, NULL)) {
            g_key_file_remove_group(k, "folders", NULL);
            g_key_file_save_to_file(k, path, NULL);
        }
    }
    if (now_ws && g_strcmp0(now_ws, sync_ws) != 0) notion_set("sync", "workspace", now_ws);
    running = TRUE;
    full_pass = full;
    seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    set_state(SYNC_BUSY, NULL);
    add(step_root, NULL, NULL, NULL);
    GPtrArray *all = store_notes();
    for (guint i = 0; i < all->len; i++) add(step_push, ((Note *)all->pdata[i])->id, NULL, NULL);
    if (full) {
        add(step_list_root, NULL, NULL, NULL);
        add(step_missing, NULL, NULL, NULL);
    }
    next();
}

void sync_now(void) {
    notion_set("account", "needs-sign-in", NULL);
    start_pass(TRUE);
}

static gboolean push_later(gpointer data) {
    (void)data;
    push_timer = 0;
    start_pass(FALSE);
    return G_SOURCE_REMOVE;
}

static gboolean pass_later(gpointer data) {
    (void)data;
    start_pass(TRUE);
    return G_SOURCE_CONTINUE;
}

static void on_store(StoreEvent e, Note *n, gpointer data) {
    (void)n; (void)data;
    if (e == STORE_FOLDERS_CHANGED) {
        /* a renamed folder keeps its page: an unknown folder name takes over a name that is gone */
        GPtrArray *folders = store_folders();
        g_autoptr(GKeyFile) k = g_key_file_new();
        g_auto(GStrv) keys = NULL;
        g_autofree char *path = g_build_filename(g_get_user_config_dir(), "stillo", "notes", "notion.ini", NULL);
        if (g_key_file_load_from_file(k, path, 0, NULL)) keys = g_key_file_get_keys(k, "folders", NULL, NULL);
        const char *gone = NULL, *fresh = NULL;
        int gone_n = 0, fresh_n = 0;
        for (int i = 0; keys && keys[i]; i++)
            if (!g_ptr_array_find_with_equal_func(folders, keys[i], g_str_equal, NULL)) { gone = keys[i]; gone_n++; }
        for (guint i = 0; i < folders->len; i++)
            if (!keys || !g_strv_contains((const char *const *)keys, folders->pdata[i])) { fresh = folders->pdata[i]; fresh_n++; }
        if (gone_n == 1 && fresh_n == 1 && enabled()) {
            g_autofree char *id = notion_get("folders", gone);
            notion_set("folders", gone, NULL);
            notion_set("folders", fresh, id);
            notion_update(id, fresh, NULL, NULL, NULL);
        }
    }
    if (!enabled()) return;
    if (push_timer) g_source_remove(push_timer);
    push_timer = g_timeout_add_seconds(PUSH_DELAY, push_later, NULL);
}

static void on_pref(GSettings *s, const char *key, gpointer data) {
    (void)s; (void)key; (void)data;
    if (enabled()) start_pass(TRUE);
    else set_state(SYNC_OFF, NULL);
}

/* Settings signs in and out by changing notion.ini: watch it. */
static void on_ini(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent ev, gpointer data) {
    (void)m; (void)f; (void)o; (void)data;
    if (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && ev != G_FILE_MONITOR_EVENT_DELETED &&
        ev != G_FILE_MONITOR_EVENT_CREATED)
        return;
    tell();
}

void sync_init(void) {
    store_listen(on_store, NULL);
    g_signal_connect(notes_prefs, "changed::notion-sync", G_CALLBACK(on_pref), NULL);
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "stillo", "notes", "notion.ini", NULL);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    GFileMonitor *mon = g_file_monitor_file(file, G_FILE_MONITOR_NONE, NULL, NULL);
    if (mon) g_signal_connect(mon, "changed", G_CALLBACK(on_ini), NULL); /* lives as long as the app */
    pass_timer = g_timeout_add_seconds(PASS_EVERY, pass_later, NULL);
    if (enabled()) start_pass(TRUE);
}

/* ---------------------------------------------------------------- pages saved from the Notion browser */

Note *sync_save_page_as_note(NotionPage *page, const char *folder, gboolean keep_linked) {
    g_autofree char *text = join_page(page->title, page->content);
    Note *n = store_new(folder, text);
    if (keep_linked) {
        g_autofree char *remote = page_fingerprint(page);
        g_autofree char *local = fingerprint(n->text);
        note_set_meta(n, "notion", page->id);
        note_set_meta(n, "notion-local", local);
        note_set_meta(n, "notion-remote", remote);
        note_set_meta(n, "notion-parent", "elsewhere"); /* not under Stillo Notes: left where it is */
    }
    store_save(n);
    return n;
}
