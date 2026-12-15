/* Quick Note: a small window for catching a thought in one step (Super+N, or the desktop widget).
 * What you type is saved as you go into the folder chosen in Settings > Notes; Esc or Ctrl+Return closes it.
 * Closing an empty Quick Note leaves nothing behind. */
#include "notes.h"

typedef struct {
    GtkWidget *window, *editor, *toast, *mic, *status;
    Note *note;
    guint save_id;
    char *initial; /* the text it opened with: closing it unchanged leaves nothing behind */
} Quick;

static void quick_store_event(StoreEvent e, Note *n, gpointer data) {
    Quick *q = data;
    if (e == STORE_NOTE_REMOVED && n == q->note) q->note = NULL;
}

static gboolean quick_save(gpointer data) {
    Quick *q = data;
    q->save_id = 0;
    if (q->note && !q->note->trashed) store_save(q->note);
    return G_SOURCE_REMOVE;
}

static void quick_changed(GtkTextBuffer *b, Quick *q) {
    (void)b;
    g_autofree char *text = editor_get_text(q->editor);
    g_autofree char *trimmed = g_strstrip(g_strdup(text));
    if (!q->note && !*trimmed) return;
    if (!q->note) {
        g_autofree char *folder = notes_prefs ? g_settings_get_string(notes_prefs, "quick-folder") : g_strdup("");
        q->note = store_new(folder, "");
    }
    store_set_text(q->note, text);
    if (q->save_id) g_source_remove(q->save_id);
    q->save_id = g_timeout_add(500, quick_save, q);
    gtk_label_set_text(GTK_LABEL(q->status), *q->note->folder ? q->note->folder : "Saved in Notes");
}

static gboolean quick_focus_out(GtkWidget *w, GdkEvent *e, Quick *q) {
    (void)w; (void)e;
    if (q->save_id) {
        g_source_remove(q->save_id);
        q->save_id = 0;
        quick_save(q);
    }
    return FALSE;
}

static void quick_destroy(GtkWidget *w, Quick *q) {
    (void)w;
    if (q->save_id) {
        g_source_remove(q->save_id);
        quick_save(q);
    }
    if (q->note && !q->note->trashed) {
        g_autofree char *kept = g_strstrip(g_strdup(q->note->text));
        g_autofree char *initial = g_strstrip(g_strdup(q->initial ? q->initial : ""));
        if (!*kept || (*initial && g_str_equal(kept, initial))) store_delete(q->note);
    }
    g_free(q->initial);
    store_unlisten(q);
    g_free(q);
}

static void open_in_notes(GtkButton *b, Quick *q) {
    (void)b;
    if (q->save_id) {
        g_source_remove(q->save_id);
        quick_save(q);
    }
    GApplication *app = g_application_get_default();
    g_autofree char *id = q->note ? g_strdup(q->note->id) : NULL;
    gtk_widget_destroy(q->window);
    GtkWidget *main = NULL;
    for (GList *l = gtk_application_get_windows(GTK_APPLICATION(app)); l; l = l->next)
        if (g_object_get_data(l->data, "notes-main")) main = l->data;
    if (!main) main = notes_window_new(GTK_APPLICATION(app));
    if (id) notes_window_open_note(main, id);
    gtk_window_present(GTK_WINDOW(main));
}

static void quick_mic(GtkButton *b, Quick *q) {
    (void)b;
    dictation_toggle(q->editor, q->toast, q->mic);
}

static void quick_check(GtkButton *b, Quick *q) {
    (void)b;
    editor_toggle_check_list(q->editor);
    gtk_widget_grab_focus(q->editor);
}

static gboolean quick_key(GtkWidget *w, GdkEventKey *ev, Quick *q) {
    guint mods = ev->state & gtk_accelerator_get_default_mod_mask();
    if (ev->keyval == GDK_KEY_Escape && mods == 0 && !voice_listening()) {
        gtk_widget_destroy(w);
        return TRUE;
    }
    if ((ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter) && mods == GDK_CONTROL_MASK) {
        gtk_widget_destroy(w);
        return TRUE;
    }
    if (ev->keyval == GDK_KEY_d && mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && q->mic) {
        dictation_toggle(q->editor, q->toast, q->mic);
        return TRUE;
    }
    return FALSE;
}

static GtkWidget *quick_tool(const char *icon, const char *tip) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-tool");
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    return b;
}

GtkWidget *quick_note_new(GtkApplication *app, const char *text) {
    Quick *q = g_new0(Quick, 1);
    q->window = gtk_application_window_new(app);
    GtkWindow *window = GTK_WINDOW(q->window);
    gtk_window_set_title(window, "Quick Note");
    gtk_window_set_default_size(window, 500, 360);
    gtk_window_set_position(window, GTK_WIN_POS_CENTER);
    gtk_window_set_keep_above(window, TRUE);
    gtk_window_set_role(window, "quick-note");
    GtkStyleContext *sc = gtk_widget_get_style_context(q->window);
    gtk_style_context_add_class(sc, "stillo-notes");
    gtk_style_context_add_class(sc, "nt-quick");

    q->editor = editor_new();
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(q->editor), 18);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(q->editor), 48);
    q->toast = toast_new();
    editor_set_placeholder(q->editor, "Jot something down…");

    GtkWidget *bar = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(bar), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "nt-bar");
    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *title = gtk_label_new("Quick Note");
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "title");
    q->status = gtk_label_new("Type, then press Esc");
    gtk_style_context_add_class(gtk_widget_get_style_context(q->status), "nt-saved");
    gtk_container_add(GTK_CONTAINER(titles), title);
    gtk_container_add(GTK_CONTAINER(titles), q->status);
    gtk_widget_set_valign(titles, GTK_ALIGN_CENTER);
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(bar), titles);
    GtkWidget *open = quick_tool("document-open-symbolic", "Open in Notes");
    g_signal_connect(open, "clicked", G_CALLBACK(open_in_notes), q);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(bar), open);
    GtkWidget *check = quick_tool("checkbox-checked-symbolic", "Checklist (Ctrl+Shift+L)");
    g_signal_connect(check, "clicked", G_CALLBACK(quick_check), q);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), check);
    if (agent_installed() && (!notes_prefs || g_settings_get_boolean(notes_prefs, "dictation"))) {
        q->mic = quick_tool("audio-input-microphone-symbolic", "Dictate (Ctrl+Shift+D)");
        g_signal_connect(q->mic, "clicked", G_CALLBACK(quick_mic), q);
        gtk_header_bar_pack_end(GTK_HEADER_BAR(bar), q->mic);
    }
    gtk_widget_show_all(bar);
    gtk_window_set_titlebar(window, bar);

    GtkWidget *scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroller), q->editor);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), scroller);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), q->toast);
    gtk_container_add(GTK_CONTAINER(window), overlay);
    if (notes_prefs) editor_set_scale(q->editor, g_settings_get_double(notes_prefs, "text-scale"));

    g_signal_connect(gtk_text_view_get_buffer(GTK_TEXT_VIEW(q->editor)), "changed", G_CALLBACK(quick_changed), q);
    g_signal_connect(q->window, "key-press-event", G_CALLBACK(quick_key), q);
    g_signal_connect(q->window, "destroy", G_CALLBACK(quick_destroy), q);
    g_signal_connect(q->window, "focus-out-event", G_CALLBACK(quick_focus_out), q);
    store_listen(quick_store_event, q);
    q->initial = g_strdup(text);
    if (text && *text) {
        editor_set_text(q->editor, text);
        editor_cursor_to_end(q->editor);
    }
    gtk_widget_show_all(overlay);
    gtk_widget_grab_focus(q->editor);
    return q->window;
}

/* Quick Note as a to-do list: a title and the first item, ready to type. */
GtkWidget *quick_todo_new(GtkApplication *app) {
    GtkWidget *w = quick_note_new(app, "To-Do\n- [ ] ");
    gtk_window_set_title(GTK_WINDOW(w), "Quick To-Do");
    GtkWidget *bar = gtk_window_get_titlebar(GTK_WINDOW(w));
    GtkWidget *titles = bar ? gtk_header_bar_get_custom_title(GTK_HEADER_BAR(bar)) : NULL;
    g_autoptr(GList) kids = titles ? gtk_container_get_children(GTK_CONTAINER(titles)) : NULL;
    if (kids && GTK_IS_LABEL(kids->data)) gtk_label_set_text(GTK_LABEL(kids->data), "Quick To-Do");
    return w;
}
