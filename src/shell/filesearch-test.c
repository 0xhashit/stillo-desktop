#include "filesearch.h"

#include <glib/gstdio.h>

static GMainLoop *loop;
static GPtrArray *matches;
static GError *result_error;

static void done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    matches = g_task_propagate_pointer(G_TASK(result), &result_error);
    g_main_loop_quit(loop);
}

static void selected_tree(void) {
    GError *error = NULL;
    char *root = g_dir_make_tmp("stillo-file-test-XXXXXX", &error);
    g_assert_no_error(error);
    char *visible = g_build_filename(root, "NeEdLe.txt", NULL);
    char *hidden = g_build_filename(root, ".private", NULL);
    char *inside = g_build_filename(hidden, "needle.txt", NULL);
    char *cycle = g_build_filename(root, "cycle", NULL);
    g_assert_cmpint(g_mkdir(hidden, 0700), ==, 0);
    g_assert_true(g_file_set_contents(visible, "visible", -1, NULL));
    g_assert_true(g_file_set_contents(inside, "private", -1, NULL));
    GFile *link = g_file_new_for_path(cycle);
    g_assert_true(g_file_make_symbolic_link(link, root, NULL, &error));
    g_assert_no_error(error);
    g_object_unref(link);

    char **roots = g_new0(char *, 4);
    roots[0] = g_strdup(root);
    roots[1] = g_strdup(hidden);
    roots[2] = g_strdup(cycle);
    GCancellable *cancel = g_cancellable_new();
    fg_file_search("needle", roots, cancel, done);
    g_main_loop_run(loop);
    g_assert_no_error(result_error);
    g_assert_cmpuint(matches->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(matches, 0), ==, visible);
    g_clear_pointer(&matches, g_ptr_array_unref);

    g_cancellable_cancel(cancel);
    roots = g_new0(char *, 2);
    roots[0] = g_strdup(root);
    fg_file_search("needle", roots, cancel, done);
    g_main_loop_run(loop);
    g_assert_error(result_error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&result_error);
    g_object_unref(cancel);

    g_assert_cmpint(g_remove(cycle), ==, 0);
    g_assert_cmpint(g_remove(inside), ==, 0);
    g_assert_cmpint(g_rmdir(hidden), ==, 0);
    g_assert_cmpint(g_remove(visible), ==, 0);
    g_assert_cmpint(g_rmdir(root), ==, 0);
    g_free(cycle); g_free(inside); g_free(hidden); g_free(visible); g_free(root);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    loop = g_main_loop_new(NULL, FALSE);
    g_test_add_func("/filesearch/selection-hidden-links-cancellation", selected_tree);
    int status = g_test_run();
    g_main_loop_unref(loop);
    return status;
}
