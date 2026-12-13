#include "filesearch.h"
#include <string.h>

typedef struct {
    char *needle;
    char **roots;
} Request;

typedef struct {
    GFile *folder;
    guint depth;
} Folder;

static void free_request(gpointer data) {
    Request *request = data;
    g_free(request->needle);
    g_strfreev(request->roots);
    g_free(request);
}

static void free_folder(gpointer data) {
    Folder *item = data;
    g_object_unref(item->folder);
    g_free(item);
}

static void enqueue(GQueue *queue, GFile *file, guint depth) {
    Folder *item = g_new(Folder, 1);
    item->folder = file;
    item->depth = depth;
    g_queue_push_tail(queue, item);
}

static gboolean hidden_component(const char *path) {
    char **components = g_strsplit(path, G_DIR_SEPARATOR_S, -1);
    gboolean hidden = FALSE;
    for (guint i = 0; components[i] && !hidden; i++)
        hidden = components[i][0] == '.';
    g_strfreev(components);
    return hidden;
}

static void scan(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source;
    Request *request = data;
    GQueue queue = G_QUEUE_INIT;
    GHashTable *found = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    guint visited = 0, queued = 0;
    gint64 deadline = g_get_monotonic_time() + 1200 * G_TIME_SPAN_MILLISECOND;
    for (guint i = 0; request->roots[i] && queued < 256; i++) {
        const char *path = request->roots[i];
        char *expanded = g_str_has_prefix(path, "~/") ? g_build_filename(g_get_home_dir(), path + 2, NULL) : NULL;
        if (expanded) path = expanded;
        char *canonical = g_path_is_absolute(path) ? g_canonicalize_filename(path, NULL) : NULL;
        if (canonical && !hidden_component(canonical)) {
            GFile *file = g_file_new_for_path(canonical);
            if (g_file_query_file_type(file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel) == G_FILE_TYPE_DIRECTORY) {
                enqueue(&queue, file, 0);
                queued++;
            } else g_object_unref(file);
        }
        g_free(canonical);
        g_free(expanded);
    }
    while (!g_queue_is_empty(&queue) && visited < 6000 && paths->len < 20 &&
           !g_cancellable_is_cancelled(cancel) && g_get_monotonic_time() < deadline) {
        Folder *folder = g_queue_pop_head(&queue);
        GFileEnumerator *listing = g_file_enumerate_children(folder->folder,
            "standard::name,standard::type,standard::is-hidden,standard::is-symlink",
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, NULL);
        GFileInfo *info;
        while (listing && visited < 6000 && paths->len < 20 && !g_cancellable_is_cancelled(cancel) &&
               g_get_monotonic_time() < deadline && (info = g_file_enumerator_next_file(listing, cancel, NULL))) {
            visited++;
            const char *name = g_file_info_get_name(info);
            GFileType type = g_file_info_get_file_type(info);
            if (name && name[0] != '.' && !g_file_info_get_is_hidden(info) && !g_file_info_get_is_symlink(info)) {
                if (type == G_FILE_TYPE_DIRECTORY && folder->depth < 7 && queued < 256) {
                    enqueue(&queue, g_file_get_child(folder->folder, name), folder->depth + 1);
                    queued++;
                } else if (type == G_FILE_TYPE_REGULAR) {
                    char *display = g_filename_display_name(name);
                    char *folded = g_utf8_casefold(display, -1);
                    if (strstr(folded, request->needle)) {
                        GFile *file = g_file_get_child(folder->folder, name);
                        char *path = g_file_get_path(file);
                        if (path && g_hash_table_add(found, g_strdup(path))) g_ptr_array_add(paths, path);
                        else g_free(path);
                        g_object_unref(file);
                    }
                    g_free(folded);
                    g_free(display);
                }
            }
            g_object_unref(info);
        }
        g_clear_object(&listing);
        free_folder(folder);
    }
    g_queue_clear_full(&queue, free_folder);
    g_hash_table_unref(found);
    g_task_return_pointer(task, paths, (GDestroyNotify)g_ptr_array_unref);
}

void fg_file_search(const char *text, char **folders, GCancellable *cancel, GAsyncReadyCallback ready) {
    Request *request = g_new(Request, 1);
    request->needle = g_utf8_casefold(text, -1);
    if (!folders || !folders[0]) {
        g_strfreev(folders);
        folders = g_new0(char *, 2);
        const char *documents = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
        folders[0] = documents && !g_str_equal(documents, g_get_home_dir()) ? g_strdup(documents) :
                     g_build_filename(g_get_home_dir(), "Documents", NULL);
    }
    request->roots = folders;
    GTask *task = g_task_new(NULL, cancel, ready, NULL);
    g_task_set_task_data(task, request, free_request);
    g_task_run_in_thread(task, scan);
    g_object_unref(task);
}
