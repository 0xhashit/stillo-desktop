/* Notes on disk. Every note is a Markdown file in ~/.local/share/stillo/notes (or $STILLO_NOTES_DIR):
 *
 *   ---
 *   id: n20261214T120000-4f2a
 *   created: 2026-12-14T12:00:00+01:00
 *   modified: 2026-12-14T12:05:10+01:00
 *   pinned: true
 *   ---
 *   # Shopping
 *   - [ ] milk
 *
 * Folders are subfolders. Deleted notes move to .trash with a "folder:" line that remembers where they were,
 * and are removed for good after 30 days. Files are written atomically, so a crash never leaves half a note. */
#include "notes.h"
#include <glib/gstdio.h>
#include <string.h>

#define TRASH ".trash"
#define TRASH_DAYS 30

static char *root;
static GPtrArray *notes, *folders;
typedef struct {
    StoreListener fn;
    gpointer data;
} Listener;
static GArray *listeners;

static void emit(StoreEvent e, Note *n) {
    if (!listeners) return;
    /* A copy, so a listener may unlisten while being told. */
    g_autoptr(GArray) copy = g_array_copy(listeners);
    for (guint i = 0; i < copy->len; i++) {
        Listener *l = &g_array_index(copy, Listener, i);
        l->fn(e, n, l->data);
    }
}

void store_listen(StoreListener fn, gpointer data) {
    if (!listeners) listeners = g_array_new(FALSE, FALSE, sizeof(Listener));
    Listener l = {fn, data};
    g_array_append_val(listeners, l);
}

void store_unlisten(gpointer data) {
    for (guint i = listeners ? listeners->len : 0; i > 0; i--)
        if (g_array_index(listeners, Listener, i - 1).data == data) g_array_remove_index(listeners, i - 1);
}

const char *store_dir(void) { return root; }
GPtrArray *store_notes(void) { return notes; }
GPtrArray *store_folders(void) { return folders; }

static void note_free(Note *n) {
    g_free(n->id); g_free(n->path); g_free(n->folder); g_free(n->text); g_free(n->title); g_free(n->snippet);
    g_free(n->extra);
    g_free(n);
}

/* ---------------------------------------------------------------- extra front matter (sync links) */

char *note_meta(Note *n, const char *key) {
    g_auto(GStrv) lines = g_strsplit(n->extra ? n->extra : "", "\n", -1);
    size_t klen = strlen(key);
    for (int i = 0; lines[i]; i++)
        if (strncmp(lines[i], key, klen) == 0 && lines[i][klen] == ':') return g_strstrip(g_strdup(lines[i] + klen + 1));
    return NULL;
}

/* An unchecked "- [ ] " item anywhere in the note. */
gboolean note_has_open_items(const Note *n) {
    for (const char *s = n->text; s && *s;) {
        const char *t = s;
        while (*t == ' ' || *t == '\t') t++;
        if ((t[0] == '-' || t[0] == '*' || t[0] == '+') && t[1] == ' ' && t[2] == '[' && t[3] == ' ' && t[4] == ']') return TRUE;
        s = strchr(s, '\n');
        if (s) s++;
    }
    return FALSE;
}

void note_set_meta(Note *n, const char *key, const char *value) {
    g_auto(GStrv) lines = g_strsplit(n->extra ? n->extra : "", "\n", -1);
    size_t klen = strlen(key);
    GString *out = g_string_new(NULL);
    for (int i = 0; lines[i]; i++) {
        if (!*lines[i] || (strncmp(lines[i], key, klen) == 0 && lines[i][klen] == ':')) continue;
        g_string_append_printf(out, "%s\n", lines[i]);
    }
    if (value && *value) g_string_append_printf(out, "%s: %s\n", key, value);
    g_free(n->extra);
    n->extra = g_string_free(out, FALSE);
}

/* ---------------------------------------------------------------- titles and snippets */

/* The text of a line without its Markdown markers: "# Shopping" -> "Shopping", "- [ ] milk" -> "milk". */
static char *plain_line(const char *line, gssize len) {
    g_autofree char *s = g_strndup(line, len < 0 ? (gssize)strlen(line) : len);
    char *p = g_strstrip(s);
    while (*p == '#') p++;
    while (*p == '>') p++;
    p = g_strchug(p);
    if ((p[0] == '-' || p[0] == '*' || p[0] == '+') && p[1] == ' ') p = g_strchug(p + 2);
    if (p[0] == '[' && (p[1] == ' ' || p[1] == 'x' || p[1] == 'X') && p[2] == ']') p = g_strchug(p + 3);
    GString *out = g_string_new(NULL);
    for (; *p; p++) /* drop emphasis markers, keep the words */
        if (*p != '*' && *p != '`' && !(p[0] == '~' && p[1] == '~') && !(p[0] == '~' && p > s && p[-1] == '~'))
            g_string_append_c(out, *p);
    return g_string_free(out, FALSE);
}

char *note_title_of(const char *text) {
    const char *p = text ? text : "";
    while (*p) {
        size_t len = strcspn(p, "\n");
        g_autofree char *line = plain_line(p, len);
        if (*line && !g_str_has_prefix(line, "```")) {
            if (g_utf8_strlen(line, -1) > 120) {
                char *end = g_utf8_offset_to_pointer(line, 120);
                *end = 0;
            }
            return g_steal_pointer(&line);
        }
        p += len;
        if (*p) p++;
    }
    return g_strdup("");
}

char *note_snippet_of(const char *text) {
    const char *p = text ? text : "";
    gboolean title_seen = FALSE;
    GString *out = g_string_new(NULL);
    while (*p && out->len < 200) {
        size_t len = strcspn(p, "\n");
        g_autofree char *line = plain_line(p, len);
        if (*line && !g_str_has_prefix(line, "```")) {
            if (!title_seen) title_seen = TRUE;
            else {
                if (out->len) g_string_append_c(out, ' ');
                g_string_append(out, line);
            }
        }
        p += len;
        if (*p) p++;
    }
    return g_string_free(out, FALSE);
}

static void refresh_derived(Note *n) {
    g_free(n->title);
    g_free(n->snippet);
    n->title = note_title_of(n->text);
    n->snippet = note_snippet_of(n->text);
}

/* ---------------------------------------------------------------- reading and writing */

static gint64 parse_time(const char *value) {
    g_autoptr(GDateTime) t = g_date_time_new_from_iso8601(value, NULL);
    return t ? g_date_time_to_unix(t) : 0;
}

static char *format_time(gint64 when) {
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(when);
    return g_date_time_format(t, "%Y-%m-%dT%H:%M:%S%:z");
}

static char *new_id(void) {
    g_autoptr(GDateTime) now = g_date_time_new_now_utc();
    g_autofree char *stamp = g_date_time_format(now, "%Y%m%dT%H%M%S");
    return g_strdup_printf("n%s-%04x", stamp, g_random_int_range(0, 0x10000));
}

static Note *read_note(const char *path, const char *folder, gboolean trashed) {
    g_autofree char *data = NULL;
    gsize size = 0;
    if (!g_file_get_contents(path, &data, &size, NULL) || !g_utf8_validate(data, size, NULL)) return NULL;
    Note *n = g_new0(Note, 1);
    n->path = g_strdup(path);
    n->folder = g_strdup(folder);
    n->trashed = trashed;
    GString *extra = g_string_new(NULL);
    const char *body = data;
    if (g_str_has_prefix(data, "---\n")) {
        const char *end = strstr(data + 4, "\n---");
        if (end && (end[4] == '\n' || end[4] == 0)) {
            g_autofree char *head = g_strndup(data + 4, end - data - 4);
            g_auto(GStrv) lines = g_strsplit(head, "\n", -1);
            for (int i = 0; lines[i]; i++) {
                char *colon = strchr(lines[i], ':');
                if (!colon) continue;
                g_autofree char *key = g_strstrip(g_strndup(lines[i], colon - lines[i]));
                g_autofree char *value = g_strstrip(g_strdup(colon + 1));
                if (g_str_equal(key, "id")) n->id = g_strdup(value);
                else if (g_str_equal(key, "created")) n->created = parse_time(value);
                else if (g_str_equal(key, "modified")) n->modified = parse_time(value);
                else if (g_str_equal(key, "pinned")) n->pinned = g_str_equal(value, "true");
                else if (g_str_equal(key, "folder") && trashed) {
                    g_free(n->folder);
                    n->folder = g_strdup(value);
                } else
                    g_string_append_printf(extra, "%s\n", lines[i]);
            }
            body = end + 4;
            if (*body == '\n') body++;
        }
    }
    n->text = g_strdup(body);
    n->extra = g_string_free(extra, FALSE);
    if (!n->id) {
        g_autofree char *base = g_path_get_basename(path);
        n->id = g_strndup(base, strlen(base) - 3);
    }
    if (!n->modified || !n->created) {
        GStatBuf st;
        gint64 mtime = g_stat(path, &st) == 0 ? (gint64)st.st_mtime : g_get_real_time() / G_USEC_PER_SEC;
        if (!n->modified) n->modified = mtime;
        if (!n->created) n->created = n->modified;
    }
    refresh_derived(n);
    return n;
}

static char *folder_path(const char *folder) {
    return folder && *folder ? g_build_filename(root, folder, NULL) : g_strdup(root);
}

static char *path_for(Note *n) {
    g_autofree char *dir = n->trashed ? g_build_filename(root, TRASH, NULL) : folder_path(n->folder);
    g_autofree char *name = g_strconcat(n->id, ".md", NULL);
    return g_build_filename(dir, name, NULL);
}

gboolean store_save(Note *n) {
    g_autofree char *created = format_time(n->created), *modified = format_time(n->modified);
    GString *out = g_string_new("---\n");
    g_string_append_printf(out, "id: %s\ncreated: %s\nmodified: %s\n", n->id, created, modified);
    if (n->pinned) g_string_append(out, "pinned: true\n");
    if (n->trashed && n->folder && *n->folder) g_string_append_printf(out, "folder: %s\n", n->folder);
    if (n->extra) g_string_append(out, n->extra);
    g_string_append(out, "---\n");
    g_string_append(out, n->text ? n->text : "");
    g_autofree char *path = path_for(n);
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    gboolean ok = g_file_set_contents_full(path, out->str, out->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
    if (!ok) g_warning("Could not save %s: %s", path, error->message);
    g_string_free(out, TRUE);
    if (ok && n->path && !g_str_equal(n->path, path)) g_unlink(n->path);
    if (ok) {
        g_free(n->path);
        n->path = g_strdup(path);
    }
    return ok;
}

static void scan_dir(const char *dir, const char *folder, gboolean trashed) {
    g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
    if (!d) return;
    const char *name;
    while ((name = g_dir_read_name(d))) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        if (g_str_has_suffix(name, ".md") && g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
            Note *n = read_note(path, folder, trashed);
            if (n) g_ptr_array_add(notes, n);
        } else if (!trashed && !*folder && name[0] != '.' && g_file_test(path, G_FILE_TEST_IS_DIR)) {
            g_ptr_array_add(folders, g_strdup(name));
            scan_dir(path, name, FALSE);
        }
    }
}

static int folder_cmp(gconstpointer a, gconstpointer b) {
    return g_utf8_collate(*(const char **)a, *(const char **)b);
}

void store_init(void) {
    const char *env = g_getenv("STILLO_NOTES_DIR");
    root = env && *env ? g_strdup(env) : g_build_filename(g_get_user_data_dir(), "stillo", "notes", NULL);
    g_mkdir_with_parents(root, 0700);
    notes = g_ptr_array_new_with_free_func((GDestroyNotify)note_free);
    folders = g_ptr_array_new_with_free_func(g_free);
    scan_dir(root, "", FALSE);
    g_autofree char *trash = g_build_filename(root, TRASH, NULL);
    scan_dir(trash, "", TRUE);
    g_ptr_array_sort(folders, folder_cmp);
    /* Recently Deleted keeps notes for 30 days. */
    gint64 limit = g_get_real_time() / G_USEC_PER_SEC - TRASH_DAYS * 86400;
    for (guint i = notes->len; i > 0; i--) {
        Note *n = notes->pdata[i - 1];
        if (n->trashed && n->modified < limit) {
            g_unlink(n->path);
            g_ptr_array_remove_index(notes, i - 1);
        }
    }
}

Note *store_find(const char *id) {
    for (guint i = 0; id && i < notes->len; i++)
        if (g_str_equal(((Note *)notes->pdata[i])->id, id)) return notes->pdata[i];
    return NULL;
}

Note *store_new(const char *folder, const char *text) {
    Note *n = g_new0(Note, 1);
    n->id = new_id();
    while (store_find(n->id)) {
        g_free(n->id);
        n->id = new_id();
    }
    n->folder = g_strdup(folder && store_folders() && g_ptr_array_find_with_equal_func(folders, folder, g_str_equal, NULL)
                             ? folder : "");
    n->text = g_strdup(text ? text : "");
    n->created = n->modified = g_get_real_time() / G_USEC_PER_SEC;
    n->extra = g_strdup("");
    refresh_derived(n);
    g_ptr_array_add(notes, n);
    /* An empty note is written when something is typed, so an abandoned "New Note" leaves no file. */
    if (n->text[0]) store_save(n);
    emit(STORE_NOTE_ADDED, n);
    return n;
}

void store_set_text(Note *n, const char *text) {
    if (g_strcmp0(n->text, text) == 0) return;
    g_free(n->text);
    n->text = g_strdup(text);
    n->modified = g_get_real_time() / G_USEC_PER_SEC;
    refresh_derived(n);
    emit(STORE_NOTE_CHANGED, n);
}

void store_set_pinned(Note *n, gboolean pinned) {
    n->pinned = pinned;
    store_save(n);
    emit(STORE_NOTE_CHANGED, n);
}

void store_move(Note *n, const char *folder) {
    g_free(n->folder);
    n->folder = g_strdup(folder ? folder : "");
    store_save(n);
    emit(STORE_NOTE_CHANGED, n);
}

void store_trash(Note *n) {
    g_autofree char *kept = g_strstrip(g_strdup(n->text ? n->text : ""));
    if (!*kept) { /* nothing worth keeping */
        store_delete(n);
        return;
    }
    n->trashed = TRUE;
    n->pinned = FALSE;
    n->modified = g_get_real_time() / G_USEC_PER_SEC;
    store_save(n);
    emit(STORE_NOTE_CHANGED, n);
}

void store_restore(Note *n) {
    n->trashed = FALSE;
    if (n->folder && *n->folder && !g_ptr_array_find_with_equal_func(folders, n->folder, g_str_equal, NULL)) {
        g_autoptr(GError) e = NULL;
        store_folder_add(n->folder, &e);
    }
    store_save(n);
    emit(STORE_NOTE_CHANGED, n);
}

void store_delete(Note *n) {
    guint index;
    if (!g_ptr_array_find(notes, n, &index)) return;
    if (n->path) g_unlink(n->path);
    g_ptr_array_steal_index(notes, index);
    emit(STORE_NOTE_REMOVED, n); /* listeners drop their pointers, then it is freed */
    note_free(n);
}

void store_empty_trash(void) {
    for (guint i = notes->len; i > 0; i--) {
        Note *n = notes->pdata[i - 1];
        if (n->trashed) store_delete(n);
    }
}

static gboolean valid_folder(const char *name, GError **error) {
    if (!name || !*name || name[0] == '.' || strchr(name, '/') || strlen(name) > 120) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Folder names can’t be empty, start with a dot or contain “/”.");
        return FALSE;
    }
    if (g_ptr_array_find_with_equal_func(folders, name, g_str_equal, NULL)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "There is already a folder called “%s”.", name);
        return FALSE;
    }
    return TRUE;
}

gboolean store_folder_add(const char *name, GError **error) {
    if (!valid_folder(name, error)) return FALSE;
    g_autofree char *path = folder_path(name);
    if (g_mkdir_with_parents(path, 0700) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not make the folder.");
        return FALSE;
    }
    g_ptr_array_add(folders, g_strdup(name));
    g_ptr_array_sort(folders, folder_cmp);
    emit(STORE_FOLDERS_CHANGED, NULL);
    return TRUE;
}

gboolean store_folder_rename(const char *from, const char *to, GError **error) {
    if (g_strcmp0(from, to) == 0) return TRUE;
    if (!valid_folder(to, error)) return FALSE;
    g_autofree char *a = folder_path(from), *b = folder_path(to);
    if (g_rename(a, b) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not rename the folder.");
        return FALSE;
    }
    for (guint i = 0; i < folders->len; i++)
        if (g_str_equal(folders->pdata[i], from)) {
            g_free(folders->pdata[i]);
            folders->pdata[i] = g_strdup(to);
        }
    g_ptr_array_sort(folders, folder_cmp);
    for (guint i = 0; i < notes->len; i++) {
        Note *n = notes->pdata[i];
        if (g_strcmp0(n->folder, from) != 0) continue;
        g_free(n->folder);
        n->folder = g_strdup(to);
        if (n->trashed) store_save(n); /* remembers the new name */
        else {
            g_free(n->path);
            n->path = path_for(n);
        }
    }
    emit(STORE_FOLDERS_CHANGED, NULL);
    return TRUE;
}

void store_folder_delete(const char *name) {
    for (guint i = notes->len; i > 0; i--) {
        Note *n = notes->pdata[i - 1];
        if (!n->trashed && g_strcmp0(n->folder, name) == 0) store_trash(n);
    }
    g_autofree char *path = folder_path(name);
    g_rmdir(path); /* only when empty: files the app does not know stay */
    guint index;
    if (g_ptr_array_find_with_equal_func(folders, name, g_str_equal, &index)) g_ptr_array_remove_index(folders, index);
    emit(STORE_FOLDERS_CHANGED, NULL);
}
