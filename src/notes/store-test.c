/* Tests of the note files: front matter round trip, titles and snippets, folders and Recently Deleted. */
#include "notes.h"
#include <glib/gstdio.h>
#include <string.h>

static int events;
static void count(StoreEvent e, Note *n, gpointer data) { (void)e; (void)n; (void)data; events++; }

int main(void) {
    g_autofree char *dir = g_dir_make_tmp("notes-test-XXXXXX", NULL);
    g_setenv("STILLO_NOTES_DIR", dir, TRUE);
    store_init();
    store_listen(count, NULL);
    g_autofree char *title = note_title_of("\n\n# Shopping list\n- [ ] milk");
    g_assert_cmpstr(title, ==, "Shopping list");
    g_autofree char *snip = note_snippet_of("# Shopping\n- [ ] **milk**\n- [x] eggs");
    g_assert_cmpstr(snip, ==, "milk eggs");

    Note *empty = store_new("", "");
    g_assert_null(empty->path); /* not written until something is typed */
    store_delete(empty);

    Note *n = store_new("", "# Plan\nfirst line");
    g_assert_nonnull(n->path);
    g_assert_true(g_file_test(n->path, G_FILE_TEST_EXISTS));
    store_set_pinned(n, TRUE);
    g_autoptr(GError) e = NULL;
    g_assert_true(store_folder_add("Work", &e));
    g_assert_false(store_folder_add("Work", &e));
    g_clear_error(&e);
    g_assert_false(store_folder_add("a/b", &e));
    g_clear_error(&e);
    store_move(n, "Work");
    g_assert_true(strstr(n->path, "/Work/") != NULL);
    g_autofree char *id = g_strdup(n->id);
    store_trash(n);
    g_assert_true(n->trashed);
    g_assert_true(strstr(n->path, "/.trash/") != NULL);
    g_assert_true(g_str_has_suffix(n->path, ".md"));

    /* a fresh read sees the same notes */
    g_autofree char *contents = NULL;
    g_assert_true(g_file_get_contents(n->path, &contents, NULL, NULL));
    g_assert_true(strstr(contents, "folder: Work") != NULL);
    g_assert_true(strstr(contents, "# Plan\nfirst line") != NULL);
    /* sync links live in the front matter and survive a save */
    note_set_meta(n, "notion", "abc");
    note_set_meta(n, "notion-local", "1");
    note_set_meta(n, "notion", "def");
    g_autofree char *page = note_meta(n, "notion");
    g_assert_cmpstr(page, ==, "def");
    note_set_meta(n, "notion-local", NULL);
    g_autofree char *gone = note_meta(n, "notion-local");
    g_assert_null(gone);
    store_restore(n);
    g_assert_cmpstr(n->folder, ==, "Work");
    g_assert_true(store_folder_rename("Work", "Projects", &e));
    g_assert_cmpstr(n->folder, ==, "Projects");
    store_save(n);
    g_assert_true(strstr(n->path, "/Projects/") != NULL);
    store_folder_delete("Projects");
    g_assert_true(n->trashed);
    store_empty_trash();
    g_assert_null(store_find(id));
    g_assert_cmpint(events, >, 5);
    g_autofree char *cmd = g_strdup_printf("rm -rf %s", dir);
    g_assert_cmpint(system(cmd), ==, 0);
    g_print("ok\n");
    return 0;
}
