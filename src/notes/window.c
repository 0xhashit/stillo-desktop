/* The Notes window: folders on the left, the notes of the chosen folder in the middle, the note on the right.
 * Typing saves by itself; switching away from an empty new note throws it away. */
#include "notes.h"
#include <string.h>

typedef struct {
    GtkWidget *window, *outer, *inner, *sidebar, *folders, *list, *stack, *editor, *scroller, *toast, *search;
    GtkWidget *sidebar_button, *delete_button, *mic, *agent, *format, *check, *more;
    char *scope;   /* "all", "notes", "folder:<name>" or "trash" */
    char *query;   /* casefolded search words */
    Note *current;
    gboolean loading, deleting;
    guint save_id, date_id;
    GMenu *move_menu;
    /* Notion: its pages in the middle, the chosen one read-only on the right */
    GtkWidget *lists, *nlist, *nview, *nscroller, *nstatus, *sync_button, *sync_label, *nsave;
    NotionPage *npage;
    guint nsearch_id;
    int ngen;
} Win;

static Win *W(GtkWidget *w) { return g_object_get_data(G_OBJECT(gtk_widget_get_toplevel(w)), "notes-win"); }

static void open_note(Win *w, Note *n);
static void rebuild_folders(Win *w);
static void notion_scope(Win *w);
static void sync_changed(gpointer data);

/* ---------------------------------------------------------------- saving */

static gboolean save_now(gpointer data) {
    Win *w = data;
    w->save_id = 0;
    if (w->current && !w->current->trashed) {
        store_save(w->current);
        g_autofree char *when = notes_format_date(w->current->modified, TRUE);
        editor_set_date(w->editor, g_strstrip(when));
    }
    return G_SOURCE_REMOVE;
}

static void flush(Win *w) {
    if (w->save_id) {
        g_source_remove(w->save_id);
        save_now(w);
    }
}

static void buffer_changed(GtkTextBuffer *b, Win *w) {
    (void)b;
    if (w->loading || !w->current) return;
    g_autofree char *text = editor_get_text(w->editor);
    store_set_text(w->current, text);
    if (w->save_id) g_source_remove(w->save_id);
    w->save_id = g_timeout_add(600, save_now, w);
}

/* switching to another app saves at once, not 0.6 s later */
static gboolean window_focus_out(GtkWidget *widget, GdkEvent *e, Win *w) {
    (void)widget; (void)e;
    flush(w);
    return FALSE;
}

/* ---------------------------------------------------------------- the note list */

static gboolean note_matches(Win *w, Note *n) {
    if (w->query && *w->query) {
        if (n->trashed) return FALSE;
        g_autofree char *hay = g_utf8_casefold(n->text, -1);
        g_auto(GStrv) words = g_strsplit(w->query, " ", -1);
        for (int i = 0; words[i]; i++)
            if (*words[i] && !strstr(hay, words[i])) return FALSE;
        return TRUE;
    }
    if (g_str_equal(w->scope, "trash")) return n->trashed;
    if (n->trashed) return FALSE;
    if (g_str_equal(w->scope, "all")) return TRUE;
    if (g_str_equal(w->scope, "notes")) return !*n->folder;
    if (g_str_equal(w->scope, "todo")) return n == w->current || note_has_open_items(n);
    return g_str_has_prefix(w->scope, "folder:") && g_strcmp0(n->folder, w->scope + 7) == 0;
}

static Note *row_note(GtkListBoxRow *row) { return row ? g_object_get_data(G_OBJECT(row), "note") : NULL; }

static gboolean filter(GtkListBoxRow *row, gpointer data) { return note_matches(data, row_note(row)); }

static int sort(GtkListBoxRow *a, GtkListBoxRow *b, gpointer data) {
    Win *w = data;
    Note *x = row_note(a), *y = row_note(b);
    gboolean pins = !g_str_equal(w->scope, "trash");
    if (pins && x->pinned != y->pinned) return x->pinned ? -1 : 1;
    if (x->modified != y->modified) return x->modified > y->modified ? -1 : 1;
    return g_strcmp0(x->id, y->id);
}

static char *section_of(Win *w, Note *n) {
    if (n->pinned && !g_str_equal(w->scope, "trash")) return g_strdup("Pinned");
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(n->modified);
    g_autoptr(GDateTime) today = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
                                                       g_date_time_get_day_of_month(now), 0, 0, 0);
    GTimeSpan back = g_date_time_difference(today, t);
    if (back <= 0) return g_strdup("Today");
    if (back <= G_TIME_SPAN_DAY) return g_strdup("Yesterday");
    if (back <= 6 * G_TIME_SPAN_DAY) return g_strdup("Previous 7 Days");
    if (back <= 29 * G_TIME_SPAN_DAY) return g_strdup("Previous 30 Days");
    if (g_date_time_get_year(t) == g_date_time_get_year(now)) return g_date_time_format(t, "%B");
    return g_date_time_format(t, "%Y");
}

static void header(GtkListBoxRow *row, GtkListBoxRow *before, gpointer data) {
    Win *w = data;
    g_autofree char *mine = section_of(w, row_note(row));
    g_autofree char *theirs = before ? section_of(w, row_note(before)) : NULL;
    if (w->query && *w->query) {
        if (!before) {
            GtkWidget *l = gtk_label_new("Top Hits");
            gtk_label_set_xalign(GTK_LABEL(l), 0);
            gtk_style_context_add_class(gtk_widget_get_style_context(l), "nt-section");
            gtk_list_box_row_set_header(row, l);
        } else
            gtk_list_box_row_set_header(row, NULL);
        return;
    }
    if (theirs && g_str_equal(mine, theirs)) {
        GtkWidget *sep = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(sep), "nt-separator");
        gtk_list_box_row_set_header(row, sep);
        return;
    }
    GtkWidget *l = gtk_label_new(mine);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "nt-section");
    gtk_list_box_row_set_header(row, l);
}

static void fill_row(Win *w, GtkWidget *row) {
    Note *n = row_note(GTK_LIST_BOX_ROW(row));
    GtkWidget *title = g_object_get_data(G_OBJECT(row), "title"), *date = g_object_get_data(G_OBJECT(row), "date");
    GtkWidget *snippet = g_object_get_data(G_OBJECT(row), "snippet"), *folder = g_object_get_data(G_OBJECT(row), "folder");
    GtkWidget *pin = g_object_get_data(G_OBJECT(row), "pin");
    gtk_label_set_text(GTK_LABEL(title), *n->title ? n->title : "New Note");
    g_autofree char *when = notes_format_date(n->modified, FALSE);
    gtk_label_set_text(GTK_LABEL(date), when);
    gtk_label_set_text(GTK_LABEL(snippet), *n->snippet ? n->snippet : "No additional text");
    gboolean show_folder = (g_str_equal(w->scope, "all") || (w->query && *w->query)) && *n->folder;
    gtk_label_set_text(GTK_LABEL(folder), n->folder);
    gtk_widget_set_visible(folder, show_folder);
    gtk_widget_set_visible(pin, n->pinned && !n->trashed);
}

static GtkWidget *note_row(Win *w, Note *n) {
    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data(G_OBJECT(row), "note", n);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "nt-title");
    GtkWidget *pin = gtk_image_new_from_icon_name("view-pin-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(pin), "nt-pin");
    gtk_box_pack_start(GTK_BOX(top), title, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(top), pin, FALSE, FALSE, 0);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *date = gtk_label_new(NULL), *snippet = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(date), "nt-date");
    gtk_style_context_add_class(gtk_widget_get_style_context(snippet), "nt-snippet");
    gtk_label_set_xalign(GTK_LABEL(snippet), 0);
    gtk_label_set_ellipsize(GTK_LABEL(snippet), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(line), date, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), snippet, TRUE, TRUE, 0);
    GtkWidget *folder = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(folder), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(folder), "nt-folder");
    gtk_box_pack_start(GTK_BOX(box), top, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), folder, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(row), box);
    g_object_set_data(G_OBJECT(row), "title", title);
    g_object_set_data(G_OBJECT(row), "date", date);
    g_object_set_data(G_OBJECT(row), "snippet", snippet);
    g_object_set_data(G_OBJECT(row), "folder", folder);
    g_object_set_data(G_OBJECT(row), "pin", pin);
    gtk_widget_show_all(row);
    gtk_widget_set_no_show_all(folder, TRUE);
    gtk_widget_set_no_show_all(pin, TRUE);
    fill_row(w, row);
    return row;
}

static GtkWidget *find_row(Win *w, Note *n) {
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->list));
    for (GList *l = rows; l; l = l->next)
        if (row_note(l->data) == n) return l->data;
    return NULL;
}

static GtkListBoxRow *first_visible(Win *w) {
    for (int i = 0;; i++) {
        GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(w->list), i);
        if (!r) return NULL;
        if (gtk_widget_get_child_visible(GTK_WIDGET(r)) && note_matches(w, row_note(r))) return r;
    }
}

static void refresh_list(Win *w) {
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(w->list));
    gtk_list_box_invalidate_sort(GTK_LIST_BOX(w->list));
    gtk_list_box_invalidate_headers(GTK_LIST_BOX(w->list));
}

static void select_note(Win *w, Note *n) {
    GtkWidget *row = n ? find_row(w, n) : NULL;
    if (row && note_matches(w, n)) gtk_list_box_select_row(GTK_LIST_BOX(w->list), GTK_LIST_BOX_ROW(row));
    else gtk_list_box_unselect_all(GTK_LIST_BOX(w->list));
    open_note(w, row && note_matches(w, n) ? n : NULL);
}

static void select_first(Win *w) {
    GtkListBoxRow *r = first_visible(w);
    select_note(w, r ? row_note(r) : NULL);
}

static void row_selected(GtkListBox *list, GtkListBoxRow *row, Win *w) {
    (void)list;
    if (row && row_note(row) != w->current) open_note(w, row_note(row));
}

/* ---------------------------------------------------------------- the editor side */

static void update_tools(Win *w) {
    gboolean editable = w->current && !w->current->trashed;
    gtk_widget_set_sensitive(w->delete_button, w->current != NULL);
    gtk_widget_set_tooltip_text(w->delete_button, w->current && w->current->trashed ? "Delete Permanently" : "Delete Note");
    for (GtkWidget **t = (GtkWidget *[]){w->mic, w->agent, w->format, w->check, NULL}; *t; t++)
        if (*t) gtk_widget_set_sensitive(*t, editable);
    GActionMap *map = G_ACTION_MAP(w->window);
    const char *need_note[] = {"pin", "copy", "export", "move-to", "show-file", NULL};
    for (int i = 0; need_note[i]; i++) {
        GAction *a = g_action_map_lookup_action(map, need_note[i]);
        if (a) g_simple_action_set_enabled(G_SIMPLE_ACTION(a), editable);
    }
}

static void recover_clicked(GtkButton *b, Win *w) {
    (void)b;
    if (!w->current) return;
    Note *n = w->current;
    store_restore(n);
    g_autofree char *msg = *n->folder ? g_strdup_printf("Moved back to “%s”", n->folder) : g_strdup("Moved back to Notes");
    toast_show(w->toast, msg, FALSE, NULL, NULL, NULL);
}

static void open_note(Win *w, Note *n) {
    if (w->current == n) return;
    flush(w);
    if (w->current) actions_cancel(w->editor);
    if (voice_listening()) voice_stop();
    Note *old = w->current;
    w->current = n;
    w->loading = TRUE;
    /* A new note left empty is not kept. */
    if (old && !old->trashed) {
        g_autofree char *kept = g_strstrip(g_strdup(old->text));
        if (!*kept) store_delete(old);
    }
    editor_set_text(w->editor, n ? n->text : "");
    w->loading = FALSE;
    editor_set_highlight(w->editor, w->query);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(w->editor), n && !n->trashed);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(w->editor), n && !n->trashed);
    if (n) {
        g_autofree char *when = notes_format_date(n->modified, TRUE);
        editor_set_date(w->editor, g_strstrip(when));
        gtk_stack_set_visible_child_name(GTK_STACK(w->stack), "editor");
        GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w->scroller));
        gtk_adjustment_set_value(adj, 0);
        if (n->trashed)
            toast_show(w->toast, "This note is in Recently Deleted", FALSE, "Recover", G_CALLBACK(recover_clicked), w);
        if (notes_prefs) g_settings_set_string(notes_prefs, "last-note", n->id);
    } else {
        gtk_stack_set_visible_child_name(GTK_STACK(w->stack), "empty");
    }
    update_tools(w);
}

/* ---------------------------------------------------------------- the store tells us */

static void store_event(StoreEvent e, Note *n, gpointer data) {
    Win *w = data;
    GtkWidget *row;
    switch (e) {
    case STORE_NOTE_ADDED:
        gtk_container_add(GTK_CONTAINER(w->list), note_row(w, n));
        break;
    case STORE_NOTE_CHANGED:
        row = find_row(w, n);
        if (row) {
            fill_row(w, row);
            gtk_list_box_row_changed(GTK_LIST_BOX_ROW(row));
        }
        refresh_list(w);
        if (n == w->current && !note_matches(w, n) && !w->deleting) select_first(w); /* moved away or recovered */
        else if (n == w->current) {
            /* changed elsewhere (sync, a call transcript, the agent): show it, unless it is our own typing */
            g_autofree char *shown = editor_get_text(w->editor);
            if (!w->loading && g_strcmp0(shown, n->text) != 0) {
                GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w->editor));
                GtkTextIter at;
                gtk_text_buffer_get_iter_at_mark(b, &at, gtk_text_buffer_get_insert(b));
                int offset = gtk_text_iter_get_offset(&at);
                w->loading = TRUE;
                editor_set_text(w->editor, n->text);
                w->loading = FALSE;
                gtk_text_buffer_get_iter_at_offset(b, &at, offset);
                gtk_text_buffer_place_cursor(b, &at);
            }
            update_tools(w);
            gtk_text_view_set_editable(GTK_TEXT_VIEW(w->editor), !n->trashed);
            gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(w->editor), !n->trashed);
        }
        break;
    case STORE_NOTE_REMOVED:
        if (n == w->current) {
            w->current = NULL;
            if (w->save_id) g_source_remove(w->save_id);
            w->save_id = 0;
        }
        row = find_row(w, n);
        if (row) gtk_widget_destroy(row);
        if (!w->current && !w->loading) select_first(w);
        break;
    case STORE_FOLDERS_CHANGED:
        break;
    }
    rebuild_folders(w);
}

/* ---------------------------------------------------------------- the sidebar */

static int count_in(const char *scope) {
    int c = 0;
    GPtrArray *all = store_notes();
    for (guint i = 0; i < all->len; i++) {
        Note *n = all->pdata[i];
        if (g_str_equal(scope, "trash") ? n->trashed
            : n->trashed ? FALSE
            : g_str_equal(scope, "all") ? TRUE
            : g_str_equal(scope, "notes") ? !*n->folder
            : g_str_equal(scope, "todo") ? note_has_open_items(n)
            : g_str_has_prefix(scope, "folder:") && g_strcmp0(n->folder, scope + 7) == 0)
            c++;
    }
    return c;
}

static GtkWidget *folder_row(const char *scope, const char *icon, const char *label) {
    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data_full(G_OBJECT(row), "scope", g_strdup(scope), g_free);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(box), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    GtkWidget *l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), l, TRUE, TRUE, 0);
    g_autofree char *n = g_strdup_printf("%d", count_in(scope));
    GtkWidget *count = gtk_label_new(n);
    gtk_style_context_add_class(gtk_widget_get_style_context(count), "nt-count");
    gtk_box_pack_end(GTK_BOX(box), count, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(row), "count", count);
    gtk_container_add(GTK_CONTAINER(row), box);
    gtk_widget_show_all(row);
    return row;
}

static void rebuild_folders(Win *w) {
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->folders));
    g_signal_handlers_block_matched(w->folders, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, w);
    for (GList *l = rows; l; l = l->next) gtk_widget_destroy(l->data);
    gtk_container_add(GTK_CONTAINER(w->folders), folder_row("all", "view-paged-symbolic", "All Notes"));
    gtk_container_add(GTK_CONTAINER(w->folders), folder_row("todo", "checkbox-checked-symbolic", "To-Dos"));
    gtk_container_add(GTK_CONTAINER(w->folders), folder_row("notes", "folder-symbolic", "Notes"));
    GPtrArray *f = store_folders();
    for (guint i = 0; i < f->len; i++) {
        g_autofree char *scope = g_strconcat("folder:", (char *)f->pdata[i], NULL);
        gtk_container_add(GTK_CONTAINER(w->folders), folder_row(scope, "folder-symbolic", f->pdata[i]));
    }
    gtk_container_add(GTK_CONTAINER(w->folders), folder_row("trash", "user-trash-symbolic", "Recently Deleted"));
    if (notion_signed_in()) {
        GtkWidget *head = gtk_list_box_row_new();
        g_object_set_data_full(G_OBJECT(head), "scope", g_strdup(""), g_free);
        gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(head), FALSE);
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(head), FALSE);
        GtkWidget *l = gtk_label_new("Notion");
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(head), "nt-side-head");
        gtk_container_add(GTK_CONTAINER(head), l);
        gtk_widget_show_all(head);
        gtk_container_add(GTK_CONTAINER(w->folders), head);
        GtkWidget *row = folder_row("notion", "x-office-document-symbolic", "Notion Pages");
        GtkWidget *count = g_object_get_data(G_OBJECT(row), "count");
        if (count) gtk_widget_hide(count);
        gtk_container_add(GTK_CONTAINER(w->folders), row);
    }
    g_autoptr(GList) now = gtk_container_get_children(GTK_CONTAINER(w->folders));
    for (GList *l = now; l; l = l->next)
        if (g_strcmp0(g_object_get_data(l->data, "scope"), w->scope) == 0) gtk_list_box_select_row(GTK_LIST_BOX(w->folders), l->data);
    g_signal_handlers_unblock_matched(w->folders, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, w);
    /* the Move To menu follows the folders */
    g_menu_remove_all(w->move_menu);
    g_menu_append(w->move_menu, "Notes", "win.move-to::");
    for (guint i = 0; i < f->len; i++) {
        g_autofree char *action = g_strdup_printf("win.move-to::%s", (char *)f->pdata[i]);
        g_menu_append(w->move_menu, f->pdata[i], action);
    }
}

static void set_scope(Win *w, const char *scope) {
    if (g_strcmp0(w->scope, scope) == 0) return;
    g_free(w->scope);
    w->scope = g_strdup(scope);
    if (notes_prefs) g_settings_set_string(notes_prefs, "last-folder", scope);
    gtk_stack_set_visible_child_name(GTK_STACK(w->lists), g_str_equal(scope, "notion") ? "notion" : "notes");
    if (g_str_equal(scope, "notion")) {
        open_note(w, NULL);
        notion_scope(w);
        return;
    }
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->list));
    for (GList *l = rows; l; l = l->next) fill_row(w, l->data);
    refresh_list(w);
    select_first(w);
}

static void folder_selected(GtkListBox *list, GtkListBoxRow *row, Win *w) {
    (void)list;
    if (!row || !*(const char *)g_object_get_data(G_OBJECT(row), "scope")) return;
    if (w->query && *w->query) gtk_entry_set_text(GTK_ENTRY(w->search), "");
    set_scope(w, g_object_get_data(G_OBJECT(row), "scope"));
}

/* New folder, rename: a small popover with an entry. */
typedef struct {
    Win *w;
    char *from; /* NULL: a new folder */
    GtkWidget *popover, *entry, *error;
} NameAsk;

static void name_ask_free(gpointer data) {
    NameAsk *a = data;
    g_free(a->from);
    g_free(a);
}

static void name_done(GtkWidget *unused, NameAsk *a) {
    (void)unused;
    g_autofree char *name = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(a->entry))));
    g_autoptr(GError) error = NULL;
    gboolean ok = a->from ? store_folder_rename(a->from, name, &error) : store_folder_add(name, &error);
    if (!ok) {
        gtk_label_set_text(GTK_LABEL(a->error), error->message);
        gtk_widget_show(a->error);
        return;
    }
    Win *w = a->w;
    g_autofree char *scope = g_strconcat("folder:", name, NULL);
    gboolean was_current = a->from && g_str_has_prefix(w->scope, "folder:") && g_str_equal(w->scope + 7, a->from);
    gtk_popover_popdown(GTK_POPOVER(a->popover));
    if (!a->from || was_current) {
        g_free(w->scope);
        w->scope = g_strdup("");
        set_scope(w, scope);
        rebuild_folders(w);
    }
}

static void ask_name(Win *w, GtkWidget *relative, const char *from) {
    NameAsk *a = g_new0(NameAsk, 1);
    a->w = w;
    a->from = g_strdup(from);
    a->popover = gtk_popover_new(relative);
    gtk_style_context_add_class(gtk_widget_get_style_context(a->popover), "nt-popover");
    g_object_set_data_full(G_OBJECT(a->popover), "ask", a, name_ask_free);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 6);
    GtkWidget *title = gtk_label_new(from ? "Rename Folder" : "New Folder");
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "nt-style-subheading");
    a->entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(a->entry), from ? from : "");
    gtk_entry_set_placeholder_text(GTK_ENTRY(a->entry), "Name");
    gtk_entry_set_width_chars(GTK_ENTRY(a->entry), 24);
    a->error = gtk_label_new(NULL);
    gtk_label_set_line_wrap(GTK_LABEL(a->error), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(a->error), 30);
    gtk_label_set_xalign(GTK_LABEL(a->error), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(a->error), "nt-menu-hint");
    GtkWidget *ok = gtk_button_new_with_label(from ? "Rename" : "Create");
    gtk_style_context_add_class(gtk_widget_get_style_context(ok), "suggested-action");
    gtk_widget_set_halign(ok, GTK_ALIGN_END);
    g_signal_connect(a->entry, "activate", G_CALLBACK(name_done), a);
    g_signal_connect(ok, "clicked", G_CALLBACK(name_done), a);
    gtk_container_add(GTK_CONTAINER(box), title);
    gtk_container_add(GTK_CONTAINER(box), a->entry);
    gtk_container_add(GTK_CONTAINER(box), a->error);
    gtk_container_add(GTK_CONTAINER(box), ok);
    gtk_widget_show_all(box);
    gtk_widget_hide(a->error);
    gtk_container_add(GTK_CONTAINER(a->popover), box);
    g_signal_connect(a->popover, "closed", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_popover_popup(GTK_POPOVER(a->popover));
    gtk_widget_grab_focus(a->entry);
}

static gboolean confirm(Win *w, const char *title, const char *detail, const char *action) {
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(w->window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", detail);
    gtk_dialog_add_button(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *b = gtk_dialog_add_button(GTK_DIALOG(d), action, GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "destructive-action");
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    int r = gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
    return r == GTK_RESPONSE_ACCEPT;
}

static void folder_menu_rename(GtkMenuItem *item, Win *w) {
    GtkWidget *row = g_object_get_data(G_OBJECT(item), "row");
    const char *scope = g_object_get_data(G_OBJECT(row), "scope");
    ask_name(w, row, scope + 7);
}

static void folder_menu_delete(GtkMenuItem *item, Win *w) {
    GtkWidget *row = g_object_get_data(G_OBJECT(item), "row");
    g_autofree char *name = g_strdup((char *)g_object_get_data(G_OBJECT(row), "scope") + 7);
    g_autofree char *title = g_strdup_printf("Delete the folder “%s”?", name);
    if (!confirm(w, title, "Its notes move to Recently Deleted, where they stay for 30 days.", "Delete Folder")) return;
    gboolean current = g_str_has_prefix(w->scope, "folder:") && g_str_equal(w->scope + 7, name);
    store_folder_delete(name);
    if (current) set_scope(w, "notes");
    rebuild_folders(w);
}

static void empty_trash(GtkMenuItem *item, Win *w) {
    (void)item;
    if (!confirm(w, "Delete all notes in Recently Deleted?", "You can’t undo this.", "Delete All")) return;
    store_empty_trash();
}

static gboolean folders_button(GtkWidget *list, GdkEventButton *ev, Win *w) {
    if (ev->type != GDK_BUTTON_PRESS || ev->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(GTK_LIST_BOX(list), (int)ev->y);
    if (!row) return FALSE;
    const char *scope = g_object_get_data(G_OBJECT(row), "scope");
    GtkWidget *menu = gtk_menu_new();
    if (g_str_has_prefix(scope, "folder:")) {
        GtkWidget *rename = gtk_menu_item_new_with_label("Rename Folder…"), *del = gtk_menu_item_new_with_label("Delete Folder…");
        g_object_set_data(G_OBJECT(rename), "row", row);
        g_object_set_data(G_OBJECT(del), "row", row);
        g_signal_connect(rename, "activate", G_CALLBACK(folder_menu_rename), w);
        g_signal_connect(del, "activate", G_CALLBACK(folder_menu_delete), w);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), rename);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), del);
    } else if (g_str_equal(scope, "trash")) {
        GtkWidget *empty = gtk_menu_item_new_with_label("Delete All…");
        gtk_widget_set_sensitive(empty, count_in("trash") > 0);
        g_signal_connect(empty, "activate", G_CALLBACK(empty_trash), w);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), empty);
    } else {
        gtk_widget_destroy(menu);
        return FALSE;
    }
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), list, NULL);
    g_signal_connect(menu, "deactivate", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)ev);
    return TRUE;
}

static void new_folder_clicked(GtkButton *b, Win *w) { ask_name(w, GTK_WIDGET(b), NULL); }

/* ---------------------------------------------------------------- actions */

static void act_new_todo(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    notes_window_new_todo(((Win *)data)->window);
}

static void act_new_note(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    notes_window_new_note(((Win *)data)->window);
}

static void act_delete(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    Note *n = w->current;
    if (!n) return;
    if (n->trashed) {
        if (!confirm(w, "Delete this note permanently?", "You can’t undo this.", "Delete")) return;
        store_delete(n);
        return;
    }
    GtkListBoxRow *row = GTK_LIST_BOX_ROW(find_row(w, n));
    int index = row ? gtk_list_box_row_get_index(row) : 0;
    g_autofree char *id = g_strdup(n->id);
    w->deleting = TRUE;
    store_trash(n); /* an empty note is deleted outright, and n is gone */
    w->deleting = FALSE;
    n = store_find(id);
    /* the next note in the list takes its place */
    GtkListBoxRow *next = NULL;
    for (int i = index;; i++) {
        GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(w->list), i);
        if (!r) break;
        if (note_matches(w, row_note(r))) { next = r; break; }
    }
    for (int i = index - 1; !next && i >= 0; i--) {
        GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(w->list), i);
        if (r && note_matches(w, row_note(r))) next = r;
    }
    if (!n || w->current == n || !w->current) select_note(w, next ? row_note(next) : NULL);
    if (n) toast_show(w->toast, "Moved to Recently Deleted", FALSE, NULL, NULL, NULL);
}

static void act_pin(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    if (!w->current || w->current->trashed) return;
    flush(w);
    store_set_pinned(w->current, !w->current->pinned);
    toast_show(w->toast, w->current->pinned ? "Pinned" : "Unpinned", FALSE, NULL, NULL, NULL);
}

static void act_move_to(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a;
    Win *w = data;
    if (!w->current || w->current->trashed) return;
    const char *folder = g_variant_get_string(p, NULL);
    flush(w);
    store_move(w->current, folder);
    g_autofree char *msg = g_strdup_printf("Moved to “%s”", *folder ? folder : "Notes");
    toast_show(w->toast, msg, FALSE, NULL, NULL, NULL);
}

static void act_copy(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    if (!w->current) return;
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), w->current->text, -1);
    toast_show(w->toast, "Copied as Markdown", FALSE, NULL, NULL, NULL);
}

static void act_export(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    if (!w->current) return;
    GtkFileChooserNative *d = gtk_file_chooser_native_new("Export Note", GTK_WINDOW(w->window),
                                                          GTK_FILE_CHOOSER_ACTION_SAVE, "Export", "Cancel");
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(d), TRUE);
    g_autofree char *name = g_strdup_printf("%s.md", *w->current->title ? w->current->title : "Note");
    g_strdelimit(name, "/\\:", '-');
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(d), name);
    const char *docs = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
    if (docs) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(d), docs);
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(d)) == GTK_RESPONSE_ACCEPT && w->current) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        g_autoptr(GError) error = NULL;
        if (path && g_file_set_contents(path, w->current->text, -1, &error))
            toast_show(w->toast, "Exported", FALSE, NULL, NULL, NULL);
        else if (error)
            toast_show(w->toast, error->message, FALSE, NULL, NULL, NULL);
    }
    g_object_unref(d);
}

static void act_show_file(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    flush(w);
    if (!w->current || !w->current->path) {
        toast_show(w->toast, "This note isn’t saved yet: type something first", FALSE, NULL, NULL, NULL);
        return;
    }
    /* Opens the folder with the file selected, in Stillo Files or whichever file manager owns FileManager1. */
    g_autofree char *uri = g_filename_to_uri(w->current->path, NULL, NULL);
    GDBusConnection *bus = g_application_get_dbus_connection(g_application_get_default());
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&b, "s", uri);
    if (bus)
        g_dbus_connection_call(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                               "org.freedesktop.FileManager1", "ShowItems", g_variant_new("(ass)", &b, ""), NULL,
                               G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void act_search(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    gtk_widget_grab_focus(((Win *)data)->search);
}

static void act_sidebar(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    gboolean show = !gtk_widget_get_visible(w->sidebar);
    gtk_widget_set_visible(w->sidebar, show);
    if (notes_prefs) g_settings_set_boolean(notes_prefs, "sidebar-visible", show);
}

static void act_dictate(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    if (w->mic && w->current && !w->current->trashed) dictation_toggle(w->editor, w->toast, w->mic);
}

static void act_zoom(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a;
    Win *w = data;
    int step = g_variant_get_int32(p);
    double scale = notes_prefs ? g_settings_get_double(notes_prefs, "text-scale") : 1.0;
    scale = step == 0 ? 1.0 : CLAMP(scale + step * 0.1, 0.7, 2.0);
    if (notes_prefs) g_settings_set_double(notes_prefs, "text-scale", scale);
    else editor_set_scale(w->editor, scale);
}

static void act_transcribe(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Win *w = data;
    transcribe_start(gtk_window_get_application(GTK_WINDOW(w->window)));
}

static void act_settings(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p; (void)data;
    g_spawn_command_line_async("stillo-settings --page notes", NULL);
}

/* ---------------------------------------------------------------- Notion pages */

/* Async answers check that the window is still there, and still waiting for that answer. */
typedef struct {
    GWeakRef window;
    int gen;
} Ask;

static Ask *ask_new(Win *w) {
    Ask *a = g_new0(Ask, 1);
    g_weak_ref_init(&a->window, w->window);
    a->gen = ++w->ngen;
    return a;
}

static Win *ask_win(Ask *a) {
    GtkWidget *window = g_weak_ref_get(&a->window);
    Win *w = window ? g_object_get_data(G_OBJECT(window), "notes-win") : NULL;
    if (window) g_object_unref(window);
    gboolean current = w && w->ngen == a->gen;
    g_weak_ref_clear(&a->window);
    g_free(a);
    return current ? w : NULL;
}

static void nstatus(Win *w, const char *text) {
    gtk_label_set_text(GTK_LABEL(w->nstatus), text ? text : "");
    gtk_widget_set_visible(w->nstatus, text != NULL);
}

/* Notion's own tags read better as plain lines here. */
static char *readable(const char *content) {
    g_autoptr(GRegex) page = g_regex_new("<page url=\"[^\"]*\"[^>]*>([^<]*)</page>", 0, 0, NULL);
    g_autofree char *a = g_regex_replace(page, content ? content : "", -1, 0, "→ \\1", 0, NULL);
    g_autoptr(GRegex) tag = g_regex_new("</?(unknown|ancestor-path|properties|mention-[a-z]+|span|br)[^>]*>", 0, 0, NULL);
    return g_regex_replace(tag, a ? a : "", -1, 0, "", 0, NULL);
}

static void page_fetched(NotionPage *page, const char *error, gpointer data) {
    Win *w = ask_win(data);
    if (!w) return;
    if (!page) {
        toast_show(w->toast, error, FALSE, NULL, NULL, NULL);
        gtk_stack_set_visible_child_name(GTK_STACK(w->stack), "empty");
        return;
    }
    notion_page_free(w->npage);
    w->npage = g_new0(NotionPage, 1);
    w->npage->id = g_strdup(page->id);
    w->npage->title = g_strdup(page->title);
    w->npage->url = g_strdup(page->url);
    w->npage->content = g_strdup(page->content);
    g_autofree char *body = readable(page->content);
    g_autofree char *text = g_strdup_printf("%s\n%s", page->title, body);
    editor_set_text(w->nview, text);
    editor_set_date(w->nview, "From Notion");
    g_object_set_data(G_OBJECT(w->nsave), "note", NULL);
    gtk_button_set_label(GTK_BUTTON(w->nsave), sync_note_for_page(page->id) ? "Show Note" : "Save as Note");
    gtk_stack_set_visible_child_name(GTK_STACK(w->stack), "notion");
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w->nscroller));
    gtk_adjustment_set_value(adj, 0);
}

static void npage_selected(GtkListBox *list, GtkListBoxRow *row, Win *w) {
    (void)list;
    if (!row) return;
    const char *id = g_object_get_data(G_OBJECT(row), "page");
    toast_hide(w->toast);
    editor_set_text(w->nview, "");
    editor_set_date(w->nview, "Opening the page from Notion…");
    gtk_stack_set_visible_child_name(GTK_STACK(w->stack), "notion");
    notion_fetch(id, page_fetched, ask_new(w));
}

static GtkWidget *npage_row(NotionPage *p) {
    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data_full(G_OBJECT(row), "page", g_strdup(p->id), g_free);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *title = gtk_label_new(p->title);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "nt-title");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    if (p->when && *p->when) {
        GtkWidget *when = gtk_label_new(p->when);
        gtk_label_set_xalign(GTK_LABEL(when), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(when), "nt-date");
        gtk_box_pack_start(GTK_BOX(box), when, FALSE, FALSE, 0);
    }
    gtk_container_add(GTK_CONTAINER(row), box);
    gtk_widget_show_all(row);
    return row;
}

static void pages_found(GPtrArray *pages, const char *error, gpointer data) {
    Win *w = ask_win(data);
    if (!w) return;
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->nlist));
    for (GList *l = rows; l; l = l->next) gtk_widget_destroy(l->data);
    if (!pages) {
        nstatus(w, error);
        return;
    }
    nstatus(w, pages->len ? NULL : (w->query && *w->query ? "No pages found" : "No recent pages"));
    for (guint i = 0; i < pages->len; i++) gtk_container_add(GTK_CONTAINER(w->nlist), npage_row(pages->pdata[i]));
}

static gboolean notion_search_now(gpointer data) {
    Win *w = data;
    w->nsearch_id = 0;
    nstatus(w, "Looking in Notion…");
    notion_search(gtk_entry_get_text(GTK_ENTRY(w->search)), pages_found, ask_new(w));
    return G_SOURCE_REMOVE;
}

static void notion_scope(Win *w) {
    if (w->nsearch_id) g_source_remove(w->nsearch_id);
    w->nsearch_id = g_timeout_add(w->query && *w->query ? 350 : 0, notion_search_now, w);
}

static void open_in_notion(GtkButton *b, Win *w) {
    (void)b;
    if (!w->npage || !w->npage->url) return;
    gtk_show_uri_on_window(GTK_WINDOW(w->window), w->npage->url, GDK_CURRENT_TIME, NULL);
}

static void save_page(GtkButton *b, Win *w) {
    (void)b;
    if (!w->npage) return;
    const char *saved = g_object_get_data(G_OBJECT(w->nsave), "note");
    Note *have = sync_note_for_page(w->npage->id);
    if (!have && saved) have = store_find(saved);
    if (have) { /* already a note: go there */
        set_scope(w, have->trashed ? "trash" : "all");
        rebuild_folders(w);
        select_note(w, have);
        return;
    }
    gboolean linked = notes_prefs && g_settings_get_boolean(notes_prefs, "notion-sync");
    Note *n = sync_save_page_as_note(w->npage, "", linked);
    g_object_set_data_full(G_OBJECT(w->nsave), "note", g_strdup(n->id), g_free);
    toast_show(w->toast, linked ? "Saved to Notes, and kept in step with Notion" : "Saved to Notes", FALSE, NULL, NULL, NULL);
    gtk_button_set_label(GTK_BUTTON(w->nsave), "Show Note");
}

static GtkWidget *notion_view(Win *w) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "nt-notion-bar");
    GtkWidget *open = gtk_button_new_with_label("Open in Notion");
    GtkWidget *save = w->nsave = gtk_button_new_with_label("Save as Note");
    gtk_style_context_add_class(gtk_widget_get_style_context(open), "nt-pill");
    gtk_style_context_add_class(gtk_widget_get_style_context(save), "nt-pill");
    gtk_style_context_add_class(gtk_widget_get_style_context(save), "nt-pill-accent");
    g_signal_connect(open, "clicked", G_CALLBACK(open_in_notion), w);
    g_signal_connect(save, "clicked", G_CALLBACK(save_page), w);
    gtk_box_pack_end(GTK_BOX(bar), save, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), open, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), bar, FALSE, FALSE, 0);
    w->nview = editor_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(w->nview), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(w->nview), FALSE);
    w->nscroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(w->nscroller), w->nview);
    gtk_box_pack_start(GTK_BOX(box), w->nscroller, TRUE, TRUE, 0);
    return box;
}

static GtkWidget *notion_list(Win *w) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    w->nstatus = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(w->nstatus), "nt-empty");
    gtk_widget_set_margin_top(w->nstatus, 40);
    gtk_label_set_line_wrap(GTK_LABEL(w->nstatus), TRUE);
    gtk_label_set_justify(GTK_LABEL(w->nstatus), GTK_JUSTIFY_CENTER);
    gtk_widget_set_margin_start(w->nstatus, 16);
    gtk_widget_set_margin_end(w->nstatus, 16);
    gtk_widget_set_no_show_all(w->nstatus, TRUE);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "nt-list");
    w->nlist = gtk_list_box_new();
    gtk_widget_set_margin_top(w->nlist, 8);
    g_signal_connect(w->nlist, "row-selected", G_CALLBACK(npage_selected), w);
    gtk_container_add(GTK_CONTAINER(scroll), w->nlist);
    gtk_box_pack_start(GTK_BOX(box), w->nstatus, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    return box;
}

/* ---------------------------------------------------------------- the sync line in the sidebar */

static void sync_changed(gpointer data) {
    Win *w = data;
    const char *msg = NULL;
    gint64 last = 0;
    SyncState st = sync_state(&msg, &last);
    g_autofree char *text = NULL;
    switch (st) {
    case SYNC_OFF: break;
    case SYNC_BUSY: text = g_strdup("Syncing with Notion…"); break;
    case SYNC_IDLE:
        if (last) {
            g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(last);
            g_autofree char *hm = g_date_time_format(t, "%H:%M");
            text = g_strdup_printf("Synced with Notion · %s", hm);
        } else
            text = g_strdup("Notion sync is on");
        break;
    case SYNC_ERROR: text = g_strdup(msg ? msg : "Notion sync stopped"); break;
    case SYNC_SIGNED_OUT: text = g_strdup("Sign in to Notion again"); break;
    }
    gtk_widget_set_visible(w->sync_button, text != NULL);
    gtk_label_set_text(GTK_LABEL(w->sync_label), text ? text : "");
    GtkStyleContext *c = gtk_widget_get_style_context(w->sync_button);
    if (st == SYNC_ERROR || st == SYNC_SIGNED_OUT) gtk_style_context_add_class(c, "nt-sync-problem");
    else gtk_style_context_remove_class(c, "nt-sync-problem");
    gtk_widget_set_tooltip_text(w->sync_button, st == SYNC_SIGNED_OUT ? "Open Settings > Notes" : "Sync now");
    rebuild_folders(w); /* the Notion row follows the sign-in */
}

static void sync_clicked(GtkButton *b, Win *w) {
    (void)b; (void)w;
    const char *msg;
    if (sync_state(&msg, NULL) == SYNC_SIGNED_OUT) g_spawn_command_line_async("stillo-settings --page notes", NULL);
    else sync_now();
}

/* ---------------------------------------------------------------- the window */

static void check_clicked(GtkButton *b, Win *w) {
    (void)b;
    editor_toggle_check_list(w->editor);
    gtk_widget_grab_focus(w->editor);
}

static void mic_clicked(GtkButton *b, Win *w) {
    (void)b;
    dictation_toggle(w->editor, w->toast, w->mic);
}

static void search_changed(GtkSearchEntry *e, Win *w) {
    g_free(w->query);
    w->query = g_utf8_casefold(gtk_entry_get_text(GTK_ENTRY(e)), -1);
    g_strstrip(w->query);
    if (g_str_equal(w->scope, "notion")) {
        notion_scope(w);
        return;
    }
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->list));
    for (GList *l = rows; l; l = l->next) fill_row(w, l->data);
    refresh_list(w);
    editor_set_highlight(w->editor, *w->query ? gtk_entry_get_text(GTK_ENTRY(e)) : NULL);
    if (!w->current || !note_matches(w, w->current)) select_first(w);
    else {
        GtkWidget *row = find_row(w, w->current);
        if (row) gtk_list_box_select_row(GTK_LIST_BOX(w->list), GTK_LIST_BOX_ROW(row));
    }
}

static void search_stop(GtkSearchEntry *e, Win *w) {
    gtk_entry_set_text(GTK_ENTRY(e), "");
    if (w->current) gtk_widget_grab_focus(w->editor);
}

static gboolean list_button(GtkWidget *list, GdkEventButton *ev, Win *w) {
    if (ev->type != GDK_BUTTON_PRESS || ev->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(GTK_LIST_BOX(list), (int)ev->y);
    if (!row) return FALSE;
    gtk_list_box_select_row(GTK_LIST_BOX(list), row);
    open_note(w, row_note(row));
    GMenu *menu = g_menu_new();
    if (w->current && w->current->trashed) {
        g_menu_append(menu, "Recover", "win.recover");
        g_menu_append(menu, "Delete Permanently…", "win.delete-note");
    } else {
        g_menu_append(menu, w->current && w->current->pinned ? "Unpin Note" : "Pin Note", "win.pin");
        g_menu_append_submenu(menu, "Move To", G_MENU_MODEL(w->move_menu));
        GMenu *more = g_menu_new();
        g_menu_append(more, "Copy as Markdown", "win.copy");
        g_menu_append(more, "Show in Files", "win.show-file");
        g_menu_append_section(menu, NULL, G_MENU_MODEL(more));
        g_object_unref(more);
        GMenu *del = g_menu_new();
        g_menu_append(del, "Delete", "win.delete-note");
        g_menu_append_section(menu, NULL, G_MENU_MODEL(del));
        g_object_unref(del);
    }
    GtkWidget *m = gtk_menu_new_from_model(G_MENU_MODEL(menu));
    g_object_unref(menu);
    gtk_menu_attach_to_widget(GTK_MENU(m), list, NULL);
    g_signal_connect(m, "deactivate", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(m), (GdkEvent *)ev);
    return TRUE;
}

static void act_recover(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    recover_clicked(NULL, data);
}

static GtkWidget *tool(const char *icon, const char *tip) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-tool");
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    return b;
}

static void scale_changed(GSettings *s, const char *key, Win *w) {
    editor_set_scale(w->editor, g_settings_get_double(s, key));
}

static gboolean refresh_dates(gpointer data) {
    Win *w = data;
    g_autoptr(GList) rows = gtk_container_get_children(GTK_CONTAINER(w->list));
    for (GList *l = rows; l; l = l->next) fill_row(w, l->data);
    gtk_list_box_invalidate_headers(GTK_LIST_BOX(w->list));
    return G_SOURCE_CONTINUE;
}

static void window_destroy(GtkWidget *window, Win *w) {
    (void)window;
    flush(w);
    if (w->current) {
        g_autofree char *kept = g_strstrip(g_strdup(w->current->text));
        if (!*kept && !w->current->trashed) store_delete(w->current);
    }
    store_unlisten(w);
    sync_unlisten(w);
    if (w->nsearch_id) g_source_remove(w->nsearch_id);
    notion_page_free(w->npage);
    if (notes_prefs) g_signal_handlers_disconnect_by_data(notes_prefs, w);
    if (w->date_id) g_source_remove(w->date_id);
    g_free(w->scope);
    g_free(w->query);
    g_object_unref(w->move_menu);
    g_free(w);
}

static gboolean window_delete(GtkWidget *window, GdkEvent *e, Win *w) {
    (void)e;
    if (notes_prefs) {
        int width, height;
        gtk_window_get_size(GTK_WINDOW(window), &width, &height);
        if (!gtk_window_is_maximized(GTK_WINDOW(window))) {
            g_settings_set_int(notes_prefs, "window-width", width);
            g_settings_set_int(notes_prefs, "window-height", height);
        }
        g_settings_set_boolean(notes_prefs, "window-maximized", gtk_window_is_maximized(GTK_WINDOW(window)));
        g_settings_set_int(notes_prefs, "sidebar-width", gtk_paned_get_position(GTK_PANED(w->outer)));
        g_settings_set_int(notes_prefs, "list-width", gtk_paned_get_position(GTK_PANED(w->inner)));
    }
    return FALSE;
}

GtkWidget *notes_window_new(GtkApplication *app) {
    Win *w = g_new0(Win, 1);
    w->scope = g_strdup(notes_prefs ? "" : "all");
    w->move_menu = g_menu_new();
    w->window = gtk_application_window_new(app);
    GtkWindow *window = GTK_WINDOW(w->window);
    g_object_set_data(G_OBJECT(window), "notes-win", w);
    g_object_set_data(G_OBJECT(window), "notes-main", GINT_TO_POINTER(1));
    gtk_window_set_title(window, "Notes");
    gtk_style_context_add_class(gtk_widget_get_style_context(w->window), "stillo-notes");
    int width = notes_prefs ? g_settings_get_int(notes_prefs, "window-width") : 1080;
    int height = notes_prefs ? g_settings_get_int(notes_prefs, "window-height") : 700;
    gtk_window_set_default_size(window, width, height);
    if (notes_prefs && g_settings_get_boolean(notes_prefs, "window-maximized")) gtk_window_maximize(window);

    /* actions */
    static const GActionEntry entries[] = {
        {"new-note", act_new_note, NULL, NULL, NULL, {0}},
        {"new-todo", act_new_todo, NULL, NULL, NULL, {0}},
        {"delete-note", act_delete, NULL, NULL, NULL, {0}},
        {"pin", act_pin, NULL, NULL, NULL, {0}},
        {"move-to", act_move_to, "s", NULL, NULL, {0}},
        {"copy", act_copy, NULL, NULL, NULL, {0}},
        {"export", act_export, NULL, NULL, NULL, {0}},
        {"show-file", act_show_file, NULL, NULL, NULL, {0}},
        {"search", act_search, NULL, NULL, NULL, {0}},
        {"sidebar", act_sidebar, NULL, NULL, NULL, {0}},
        {"dictate", act_dictate, NULL, NULL, NULL, {0}},
        {"zoom", act_zoom, "i", NULL, NULL, {0}},
        {"recover", act_recover, NULL, NULL, NULL, {0}},
        {"settings", act_settings, NULL, NULL, NULL, {0}},
        {"transcribe", act_transcribe, NULL, NULL, NULL, {0}},
    };
    g_action_map_add_action_entries(G_ACTION_MAP(window), entries, G_N_ELEMENTS(entries), w);
    struct { const char *action; const char *keys[3]; } accels[] = {
        {"win.new-note", {"<Control>n", NULL}}, {"win.new-todo", {"<Control><Shift>n", NULL}}, {"win.search", {"<Control>f", NULL}},
        {"win.delete-note", {"<Control>Delete", NULL}}, {"win.pin", {"<Control><Shift>p", NULL}},
        {"win.sidebar", {"<Control><Alt>s", NULL}}, {"win.dictate", {"<Control><Shift>d", NULL}},
        {"win.zoom(1)", {"<Control>plus", "<Control>equal"}}, {"win.zoom(-1)", {"<Control>minus", NULL}},
        {"win.zoom(0)", {"<Control>0", NULL}}, {"win.transcribe", {"<Control><Shift>t", NULL}},
    };
    for (guint i = 0; i < G_N_ELEMENTS(accels); i++)
        gtk_application_set_accels_for_action(app, accels[i].action, accels[i].keys);

    /* the editor first: the header's tools act on it */
    w->editor = editor_new();
    editor_set_placeholder(w->editor, "Start with a title…");
    w->toast = toast_new();

    /* header */
    GtkWidget *bar = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(bar), TRUE);
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(bar), gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0));
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "nt-bar");
    w->sidebar_button = tool("sidebar-show-symbolic", "Show or hide folders (Ctrl+Alt+S)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(w->sidebar_button), "win.sidebar");
    GtkWidget *compose = tool("document-edit-symbolic", "New Note (Ctrl+N)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(compose), "win.new-note");
    w->delete_button = tool("user-trash-symbolic", "Delete Note");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(w->delete_button), "win.delete-note");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), w->sidebar_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), compose);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), w->delete_button);

    w->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(w->search), "Search");
    gtk_style_context_add_class(gtk_widget_get_style_context(w->search), "nt-search");
    gtk_widget_set_valign(w->search, GTK_ALIGN_CENTER);
    g_signal_connect(w->search, "search-changed", G_CALLBACK(search_changed), w);
    g_signal_connect(w->search, "stop-search", G_CALLBACK(search_stop), w);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->search);

    GMenu *menu = g_menu_new();
    GMenu *note = g_menu_new();
    g_menu_append(note, "Pin or Unpin Note", "win.pin");
    g_menu_append_submenu(note, "Move To", G_MENU_MODEL(w->move_menu));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(note));
    GMenu *share = g_menu_new();
    g_menu_append(share, "Copy as Markdown", "win.copy");
    g_menu_append(share, "Export…", "win.export");
    g_menu_append(share, "Show in Files", "win.show-file");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(share));
    GMenu *app_section = g_menu_new();
    g_menu_append(app_section, "New To-Do List", "win.new-todo");
    if (agent_installed()) g_menu_append(app_section, "Transcribe a Call", "win.transcribe");
    g_menu_append(app_section, "Notes Settings", "win.settings");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(app_section));
    g_object_unref(note);
    g_object_unref(share);
    g_object_unref(app_section);
    w->more = gtk_menu_button_new();
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(w->more), G_MENU_MODEL(menu));
    gtk_button_set_image(GTK_BUTTON(w->more), gtk_image_new_from_icon_name("view-more-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(w->more, "More");
    gtk_style_context_add_class(gtk_widget_get_style_context(w->more), "nt-tool");
    gtk_widget_set_valign(w->more, GTK_ALIGN_CENTER);
    g_object_unref(menu);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->more);

    if (agent_installed()) {
        if (!notes_prefs || g_settings_get_boolean(notes_prefs, "agent-actions")) {
            w->agent = agent_button_new(w->editor, w->toast);
            gtk_widget_set_valign(w->agent, GTK_ALIGN_CENTER);
            gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->agent);
        }
        if (!notes_prefs || g_settings_get_boolean(notes_prefs, "dictation")) {
            w->mic = tool("audio-input-microphone-symbolic", "Dictate (Ctrl+Shift+D)");
            g_signal_connect(w->mic, "clicked", G_CALLBACK(mic_clicked), w);
            gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->mic);
        }
    }
    w->check = tool("checkbox-checked-symbolic", "Checklist (Ctrl+Shift+L)");
    g_signal_connect(w->check, "clicked", G_CALLBACK(check_clicked), w);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->check);
    w->format = format_button_new(w->editor);
    gtk_widget_set_valign(w->format, GTK_ALIGN_CENTER);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), w->format);
    gtk_widget_show_all(bar);
    gtk_window_set_titlebar(window, bar);

    /* sidebar */
    w->sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(w->sidebar), "nt-sidebar");
    gtk_widget_set_size_request(w->sidebar, 180, -1);
    GtkWidget *fs = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fs), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    w->folders = gtk_list_box_new();
    gtk_widget_set_margin_top(w->folders, 8);
    g_signal_connect(w->folders, "row-selected", G_CALLBACK(folder_selected), w);
    g_signal_connect(w->folders, "button-press-event", G_CALLBACK(folders_button), w);
    gtk_container_add(GTK_CONTAINER(fs), w->folders);
    gtk_box_pack_start(GTK_BOX(w->sidebar), fs, TRUE, TRUE, 0);
    GtkWidget *add = gtk_button_new();
    GtkWidget *add_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_add(GTK_CONTAINER(add_box), gtk_image_new_from_icon_name("list-add-symbolic", GTK_ICON_SIZE_MENU));
    gtk_container_add(GTK_CONTAINER(add_box), gtk_label_new("New Folder"));
    gtk_container_add(GTK_CONTAINER(add), add_box);
    gtk_style_context_add_class(gtk_widget_get_style_context(add), "nt-add");
    gtk_widget_set_halign(add, GTK_ALIGN_START);
    g_signal_connect(add, "clicked", G_CALLBACK(new_folder_clicked), w);
    gtk_box_pack_end(GTK_BOX(w->sidebar), add, FALSE, FALSE, 0);
    w->sync_button = gtk_button_new();
    w->sync_label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(w->sync_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(w->sync_label), PANGO_ELLIPSIZE_END);
    gtk_container_add(GTK_CONTAINER(w->sync_button), w->sync_label);
    gtk_style_context_add_class(gtk_widget_get_style_context(w->sync_button), "nt-sync");
    g_signal_connect(w->sync_button, "clicked", G_CALLBACK(sync_clicked), w);
    gtk_box_pack_end(GTK_BOX(w->sidebar), w->sync_button, FALSE, FALSE, 0);

    /* note list */
    GtkWidget *ls = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ls), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_style_context_add_class(gtk_widget_get_style_context(ls), "nt-list");
    gtk_widget_set_size_request(ls, 240, -1);
    w->list = gtk_list_box_new();
    gtk_widget_set_margin_top(w->list, 2);
    gtk_widget_set_margin_bottom(w->list, 10);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(w->list), filter, w, NULL);
    gtk_list_box_set_sort_func(GTK_LIST_BOX(w->list), sort, w, NULL);
    gtk_list_box_set_header_func(GTK_LIST_BOX(w->list), header, w, NULL);
    GtkWidget *empty_list = gtk_label_new("No Notes");
    gtk_style_context_add_class(gtk_widget_get_style_context(empty_list), "nt-empty");
    gtk_widget_set_margin_top(empty_list, 40);
    gtk_widget_show(empty_list);
    gtk_list_box_set_placeholder(GTK_LIST_BOX(w->list), empty_list);
    g_signal_connect(w->list, "row-selected", G_CALLBACK(row_selected), w);
    g_signal_connect(w->list, "button-press-event", G_CALLBACK(list_button), w);
    gtk_container_add(GTK_CONTAINER(ls), w->list);
    w->lists = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(w->lists), ls, "notes");
    gtk_stack_add_named(GTK_STACK(w->lists), notion_list(w), "notion");
    gtk_widget_set_size_request(w->lists, 240, -1);

    /* editor */
    w->scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(w->scroller), w->editor);
    GtkWidget *empty = gtk_label_new("No Note Selected");
    gtk_style_context_add_class(gtk_widget_get_style_context(empty), "nt-empty-big");
    w->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(w->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(w->stack), notes_animations() ? 120 : 0);
    gtk_stack_add_named(GTK_STACK(w->stack), w->scroller, "editor");
    gtk_stack_add_named(GTK_STACK(w->stack), empty, "empty");
    gtk_stack_add_named(GTK_STACK(w->stack), notion_view(w), "notion");
    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), w->stack);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), w->toast);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), w->toast, FALSE);
    g_signal_connect(gtk_text_view_get_buffer(GTK_TEXT_VIEW(w->editor)), "changed", G_CALLBACK(buffer_changed), w);

    w->inner = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(w->inner), w->lists, FALSE, FALSE);
    gtk_paned_pack2(GTK_PANED(w->inner), overlay, TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(w->inner), notes_prefs ? g_settings_get_int(notes_prefs, "list-width") : 300);
    w->outer = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_pack1(GTK_PANED(w->outer), w->sidebar, FALSE, FALSE);
    gtk_paned_pack2(GTK_PANED(w->outer), w->inner, TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(w->outer), notes_prefs ? g_settings_get_int(notes_prefs, "sidebar-width") : 210);
    gtk_container_add(GTK_CONTAINER(window), w->outer);

    GPtrArray *all = store_notes();
    for (guint i = 0; i < all->len; i++) gtk_container_add(GTK_CONTAINER(w->list), note_row(w, all->pdata[i]));
    store_listen(store_event, w);
    g_signal_connect(window, "destroy", G_CALLBACK(window_destroy), w);
    g_signal_connect(window, "focus-out-event", G_CALLBACK(window_focus_out), w);
    g_signal_connect(window, "delete-event", G_CALLBACK(window_delete), w);
    if (notes_prefs) {
        g_signal_connect(notes_prefs, "changed::text-scale", G_CALLBACK(scale_changed), w);
        editor_set_scale(w->editor, g_settings_get_double(notes_prefs, "text-scale"));
    }
    w->date_id = g_timeout_add_seconds(60, refresh_dates, w);

    gtk_widget_show_all(w->outer);
    sync_listen(G_CALLBACK(sync_changed), w);
    if (notes_prefs && !g_settings_get_boolean(notes_prefs, "sidebar-visible")) gtk_widget_hide(w->sidebar);
    g_autofree char *scope = notes_prefs ? g_settings_get_string(notes_prefs, "last-folder") : g_strdup("all");
    g_autofree char *last = notes_prefs ? g_settings_get_string(notes_prefs, "last-note") : NULL;
    if ((g_str_has_prefix(scope, "folder:") && !g_ptr_array_find_with_equal_func(store_folders(), scope + 7, g_str_equal, NULL)) ||
        g_str_equal(scope, "notion")) {
        g_free(scope);
        scope = g_strdup("all");
    }
    g_free(w->scope);
    w->scope = g_strdup(*scope ? scope : "all");
    rebuild_folders(w);
    refresh_list(w);
    Note *n = store_find(last);
    if (n && note_matches(w, n)) select_note(w, n);
    else select_first(w);
    update_tools(w);
    sync_changed(w);
    return w->window;
}

void notes_window_open_note(GtkWidget *window, const char *id) {
    Win *w = W(window);
    Note *n = store_find(id);
    if (!n) return;
    if (w->query && *w->query) gtk_entry_set_text(GTK_ENTRY(w->search), "");
    if (!note_matches(w, n)) {
        g_free(w->scope);
        w->scope = g_strdup("");
        set_scope(w, n->trashed ? "trash" : "all");
        rebuild_folders(w);
    }
    select_note(w, n);
}

GtkWidget *notes_window_toast(GtkWidget *window) {
    Win *w = g_object_get_data(G_OBJECT(window), "notes-win");
    return w ? w->toast : NULL;
}

/* A note that is a to-do list from the start: a title and the first empty item, ready to type into. */
void notes_window_new_todo(GtkWidget *window) {
    Win *w = W(window);
    if (w->query && *w->query) gtk_entry_set_text(GTK_ENTRY(w->search), "");
    if (g_str_equal(w->scope, "trash") || g_str_equal(w->scope, "notion")) {
        set_scope(w, "todo");
        rebuild_folders(w);
    }
    const char *folder = g_str_has_prefix(w->scope, "folder:") ? w->scope + 7 : "";
    Note *n = store_new(folder, "To-Do\n- [ ] ");
    select_note(w, n);
    editor_cursor_to_end(w->editor);
    gtk_widget_grab_focus(w->editor);
}

void notes_window_new_note(GtkWidget *window) {
    Win *w = W(window);
    if (g_str_equal(w->scope, "todo")) { /* the compose button makes a to-do list here */
        notes_window_new_todo(window);
        return;
    }
    if (w->current && !w->current->trashed) {
        g_autofree char *kept = g_strstrip(g_strdup(w->current->text));
        if (!*kept) { /* already on an empty note */
            gtk_widget_grab_focus(w->editor);
            return;
        }
    }
    if (w->query && *w->query) gtk_entry_set_text(GTK_ENTRY(w->search), "");
    if (g_str_equal(w->scope, "trash")) {
        set_scope(w, "notes");
        rebuild_folders(w);
    }
    const char *folder = g_str_has_prefix(w->scope, "folder:") ? w->scope + 7 : "";
    Note *n = store_new(folder, "");
    select_note(w, n);
    gtk_widget_grab_focus(w->editor);
}

void notes_window_search(GtkWidget *window, const char *query) {
    Win *w = W(window);
    gtk_entry_set_text(GTK_ENTRY(w->search), query);
    gtk_widget_grab_focus(w->search);
    gtk_editable_set_position(GTK_EDITABLE(w->search), -1);
}
