/* Tools shared by the main window and Quick Note: the Format menu, dictation and the agent menu. */
#include "notes.h"
#include <glib/gstdio.h>
#include <string.h>

/* ---------------------------------------------------------------- the Format menu (Aa) */

typedef struct {
    GtkWidget *editor, *popover;
} FormatMenu;

static void style_clicked(GtkButton *b, FormatMenu *m) {
    int what = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "what"));
    gtk_popover_popdown(GTK_POPOVER(m->popover));
    if (what >= 100) {
        static const char *const markers[] = {"**", "*", "~~", "`"};
        editor_wrap(m->editor, markers[what - 100]);
    } else
        editor_line_style(m->editor, (LineStyle)what);
    gtk_widget_grab_focus(m->editor);
}

static GtkWidget *style_row(FormatMenu *m, const char *label, const char *cls, int what) {
    GtkWidget *b = gtk_button_new();
    GtkWidget *l = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    if (cls) gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
    gtk_container_add(GTK_CONTAINER(b), l);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-style");
    g_object_set_data(G_OBJECT(b), "what", GINT_TO_POINTER(what));
    g_signal_connect(b, "clicked", G_CALLBACK(style_clicked), m);
    return b;
}

static GtkWidget *chip(FormatMenu *m, const char *icon, const char *tip, int what) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-chip");
    g_object_set_data(G_OBJECT(b), "what", GINT_TO_POINTER(what));
    g_signal_connect(b, "clicked", G_CALLBACK(style_clicked), m);
    return b;
}

GtkWidget *format_button_new(GtkWidget *editor) {
    FormatMenu *m = g_new0(FormatMenu, 1);
    m->editor = editor;
    GtkWidget *button = gtk_menu_button_new();
    g_object_set_data_full(G_OBJECT(button), "format-menu", m, g_free);
    GtkWidget *label = gtk_label_new("Aa");
    gtk_container_add(GTK_CONTAINER(button), label);
    gtk_widget_set_tooltip_text(button, "Format");
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "nt-tool");
    m->popover = gtk_popover_new(button);
    gtk_style_context_add_class(gtk_widget_get_style_context(m->popover), "nt-popover");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_add(GTK_CONTAINER(box), style_row(m, "Title", "nt-style-title", LINE_TITLE));
    gtk_container_add(GTK_CONTAINER(box), style_row(m, "Heading", "nt-style-heading", LINE_HEADING));
    gtk_container_add(GTK_CONTAINER(box), style_row(m, "Subheading", "nt-style-subheading", LINE_SUBHEADING));
    gtk_container_add(GTK_CONTAINER(box), style_row(m, "Body", NULL, LINE_BODY));
    gtk_container_add(GTK_CONTAINER(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *row1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_add(GTK_CONTAINER(row1), chip(m, "view-list-bullet-symbolic", "Bulleted list", LINE_BULLET));
    gtk_container_add(GTK_CONTAINER(row1), chip(m, "view-list-ordered-symbolic", "Numbered list", LINE_NUMBERED));
    gtk_container_add(GTK_CONTAINER(row1), chip(m, "checkbox-checked-symbolic", "Checklist  (Ctrl+Shift+L)", LINE_CHECK));
    gtk_container_add(GTK_CONTAINER(row1), chip(m, "format-indent-more-symbolic", "Quote", LINE_QUOTE));
    gtk_container_add(GTK_CONTAINER(row1), chip(m, "utilities-terminal-symbolic", "Code block", LINE_CODE));
    GtkWidget *row2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_add(GTK_CONTAINER(row2), chip(m, "format-text-bold-symbolic", "Bold  (Ctrl+B)", 100));
    gtk_container_add(GTK_CONTAINER(row2), chip(m, "format-text-italic-symbolic", "Italic  (Ctrl+I)", 101));
    gtk_container_add(GTK_CONTAINER(row2), chip(m, "format-text-strikethrough-symbolic", "Strikethrough  (Ctrl+Shift+X)", 102));
    gtk_container_add(GTK_CONTAINER(row2), chip(m, "text-x-generic-symbolic", "Monospaced", 103));
    gtk_widget_set_margin_top(row1, 4);
    gtk_container_add(GTK_CONTAINER(box), row1);
    gtk_container_add(GTK_CONTAINER(box), row2);
    gtk_widget_show_all(box);
    gtk_container_add(GTK_CONTAINER(m->popover), box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(button), m->popover);
    return button;
}

/* ---------------------------------------------------------------- dictation */

static struct {
    GtkWidget *editor, *toast, *button;
    gboolean setting_up;
} dict;

static void dictation_stop_clicked(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    voice_stop();
}

static void forget_editor(GtkWidget *w, gpointer unused) {
    (void)unused;
    if (w == dict.editor) {
        voice_stop();
        dict.editor = dict.toast = dict.button = NULL;
    }
}

typedef struct {
    GWeakRef editor;
    gpointer pending;
} Refine;

static void refined(const char *text, gpointer data) {
    Refine *r = data;
    GtkWidget *editor = g_weak_ref_get(&r->editor);
    if (editor) {
        editor_dictation_settle(editor, r->pending, text);
        g_object_unref(editor);
    }
    g_weak_ref_clear(&r->editor);
    g_free(r);
}

static void heard(const char *text, gboolean final, const char *audio, gpointer unused) {
    (void)unused;
    if (!dict.editor) {
        if (audio) g_unlink(audio);
        return;
    }
    if (!text) {
        editor_dictation_end(dict.editor);
        if (dict.button) gtk_style_context_remove_class(gtk_widget_get_style_context(dict.button), "recording");
        if (dict.toast) toast_hide(dict.toast);
        g_signal_handlers_disconnect_by_func(dict.editor, forget_editor, NULL);
        dict.editor = NULL;
        return;
    }
    if (final && audio) { /* shown now, then replaced by Whisper's version with punctuation */
        /* no prompt: the text before holds Vosk's lower-case words, and Whisper would copy their style */
        Refine *r = g_new0(Refine, 1);
        r->pending = editor_dictation_pending(dict.editor, text);
        g_weak_ref_init(&r->editor, dict.editor);
        if (r->pending) whisper_refine(audio, NULL, refined, r);
        else {
            g_unlink(audio);
            refined(NULL, r);
        }
    } else if (final) editor_dictation_final(dict.editor, text);
    else editor_dictation_partial(dict.editor, text);
}

static void listen(void) {
    gtk_style_context_add_class(gtk_widget_get_style_context(dict.button), "recording");
    toast_show_live(dict.toast, "Listening… speak, then press Done", "Done", G_CALLBACK(dictation_stop_clicked), NULL);
    gtk_widget_grab_focus(dict.editor);
    voice_start(heard, NULL);
}

static void setup_progress(const char *status, double fraction, gboolean done, gpointer unused) {
    (void)unused;
    if (!dict.toast) return;
    if (!done) {
        g_autofree char *line = fraction > 0.03 ? g_strdup_printf("%s %d%%", status, (int)(fraction * 100)) : g_strdup(status);
        toast_show(dict.toast, line, TRUE, NULL, NULL, NULL);
        return;
    }
    dict.setting_up = FALSE;
    if (fraction < 0 || voice_state() != VOICE_READY) {
        toast_show(dict.toast, status && *status ? status : "Dictation could not be set up.", FALSE, NULL, NULL, NULL);
        g_signal_handlers_disconnect_by_func(dict.editor, forget_editor, NULL);
        dict.editor = NULL;
        return;
    }
    listen();
}

void dictation_toggle(GtkWidget *editor, GtkWidget *toast, GtkWidget *button) {
    if (voice_listening()) {
        voice_stop();
        return;
    }
    if (dict.setting_up) return;
    if (dict.editor) g_signal_handlers_disconnect_by_func(dict.editor, forget_editor, NULL);
    dict.editor = editor;
    dict.toast = toast;
    dict.button = button;
    g_signal_connect(editor, "destroy", G_CALLBACK(forget_editor), NULL);
    switch (voice_state()) {
    case VOICE_READY:
        listen();
        break;
    case VOICE_NEEDS_SETUP:
        /* The agent downloads Vosk and the speech model once (about 40 MB), then dictation starts. */
        dict.setting_up = TRUE;
        voice_setup(setup_progress, NULL);
        break;
    default:
        toast_show(toast, "Dictation uses Stillo Agent’s speech recognition. Install stillo-agent to dictate.", FALSE,
                   NULL, NULL, NULL);
        break;
    }
}

/* ---------------------------------------------------------------- the agent menu */

typedef enum { ACT_SUMMARY, ACT_TASKS, ACT_REWRITE, ACT_PROOFREAD, ACT_SHORTER, ACT_TRANSLATE, ACT_TITLE } Act;

static const struct {
    const char *label, *icon, *busy, *done, *system;
    gboolean on_selection;
} acts[] = {
    [ACT_SUMMARY] = {"Summarize", "view-list-bullet-symbolic", "Summarizing…", "Summary added",
                     "Summarize the note in two to five short bullet points, in the note's own language. Reply with "
                     "only a Markdown list, one '- ' item per line: no heading, no introduction.", FALSE},
    [ACT_TASKS] = {"Action Items", "checkbox-checked-symbolic", "Finding action items…", "Action items added",
                   "List the concrete tasks, decisions to follow up and deadlines in the note as a Markdown checklist, "
                   "one '- [ ] ' item per line, in the note's own language. Reply with only the checklist. If there "
                   "are none, reply with nothing at all.", FALSE},
    [ACT_REWRITE] = {"Rewrite", "document-edit-symbolic", "Rewriting…", "Rewritten",
                     "Rewrite the text so it reads clearly and naturally. Keep its meaning, tone, language and Markdown "
                     "formatting (headings, lists, checkboxes). Reply with only the rewritten text.", TRUE},
    [ACT_PROOFREAD] = {"Proofread", "tools-check-spelling-symbolic", "Proofreading…", "Corrections made",
                       "Correct the spelling, grammar and punctuation of the text. Change nothing else, keep its language "
                       "and its Markdown formatting exactly. Reply with only the corrected text.", TRUE},
    [ACT_SHORTER] = {"Make Shorter", "format-justify-left-symbolic", "Shortening…", "Made shorter",
                     "Make the text shorter and tighter while keeping every important point, its language and its "
                     "Markdown formatting. Reply with only the new text.", TRUE},
    [ACT_TRANSLATE] = {"Translate", "preferences-desktop-locale-symbolic", "Translating…", "Translated", NULL, TRUE},
    [ACT_TITLE] = {"Suggest Title", "insert-text-symbolic", "Thinking of a title…", "Title added",
                   "Suggest a short, specific title of at most seven words for the note, in its language. Reply with "
                   "only the title: no quotes, no punctuation at the end.", FALSE},
};

typedef struct {
    GtkWidget *editor, *toast;
    Act act;
    int start, end; /* the text worked on, in characters */
    GCancellable *cancel;
} Job;

static void job_free(Job *j) {
    g_clear_object(&j->cancel);
    g_free(j);
}

static void undo_clicked(GtkButton *b, GtkWidget *editor) {
    (void)b;
    editor_undo(editor);
}

static void stop_clicked(GtkButton *b, GtkWidget *editor) {
    (void)b;
    actions_cancel(editor);
}

static void open_agent_settings(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    g_spawn_command_line_async("stillo-settings --page agent", NULL);
}

/* Models like to wrap answers in a code fence or add blank lines; neither belongs in the note. */
static char *clean_reply(const char *text) {
    g_autofree char *t = g_strstrip(g_strdup(text ? text : ""));
    if (g_str_has_prefix(t, "```")) {
        char *nl = strchr(t, '\n');
        char *end = g_strrstr(t, "```");
        if (nl && end && end > nl) {
            *end = 0;
            return g_strstrip(g_strdup(nl + 1));
        }
    }
    return g_steal_pointer(&t);
}

static void replied(const char *text, const char *error, gpointer data) {
    Job *j = data;
    if (g_object_get_data(G_OBJECT(j->editor), "notes-job") == j)
        g_object_set_data(G_OBJECT(j->editor), "notes-job", NULL);
    if (!text && !error) { /* stopped */
        toast_hide(j->toast);
        g_object_unref(j->editor);
        job_free(j);
        return;
    }
    if (error) {
        gboolean settings = strstr(error, "Settings") != NULL;
        toast_show(j->toast, error, FALSE, settings ? "Open Settings" : NULL, G_CALLBACK(open_agent_settings), NULL);
        g_object_unref(j->editor);
        job_free(j);
        return;
    }
    g_autofree char *reply = clean_reply(text);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(j->editor));
    if (!*reply) {
        toast_show(j->toast, j->act == ACT_TASKS ? "No action items found" : "Stillo Agent had nothing to add", FALSE,
                   NULL, NULL, NULL);
        g_object_unref(j->editor);
        job_free(j);
        return;
    }
    editor_begin_action(j->editor);
    GtkTextIter a, z;
    switch (j->act) {
    case ACT_SUMMARY: {
        gtk_text_buffer_get_iter_at_line(b, &a, 0);
        if (!gtk_text_iter_ends_line(&a)) gtk_text_iter_forward_to_line_end(&a);
        g_autofree char *block = g_strdup_printf("\n\n## Summary\n%s\n", reply);
        gtk_text_buffer_insert(b, &a, block, -1);
        break;
    }
    case ACT_TASKS: {
        gtk_text_buffer_get_end_iter(b, &a);
        g_autofree char *block = g_strdup_printf("%s## Action items\n%s\n", gtk_text_iter_starts_line(&a) ? "\n" : "\n\n", reply);
        gtk_text_buffer_insert(b, &a, block, -1);
        break;
    }
    case ACT_TITLE: {
        gtk_text_buffer_get_iter_at_line(b, &a, 0);
        z = a;
        if (!gtk_text_iter_ends_line(&z)) gtk_text_iter_forward_to_line_end(&z);
        g_autofree char *first = gtk_text_buffer_get_slice(b, &a, &z, TRUE);
        g_autofree char *line = g_strdup_printf("# %s", g_strdelimit(reply, "\n", ' '));
        if (first[0] == '#' || !*g_strstrip(first)) gtk_text_buffer_delete(b, &a, &z);
        else line = (g_free(line), g_strdup_printf("# %s\n", g_strdelimit(reply, "\n", ' ')));
        gtk_text_buffer_get_iter_at_line(b, &a, 0);
        gtk_text_buffer_insert(b, &a, line, -1);
        break;
    }
    default:
        gtk_text_buffer_get_iter_at_offset(b, &a, j->start);
        if (j->end < 0) gtk_text_buffer_get_end_iter(b, &z);
        else gtk_text_buffer_get_iter_at_offset(b, &z, j->end);
        gtk_text_buffer_delete(b, &a, &z);
        gtk_text_buffer_insert(b, &a, reply, -1);
        if (j->end >= 0) { /* keep the new text selected, as the old one was */
            GtkTextIter s;
            gtk_text_buffer_get_iter_at_offset(b, &s, j->start);
            gtk_text_buffer_select_range(b, &s, &a);
        }
        break;
    }
    editor_end_action(j->editor);
    toast_show(j->toast, acts[j->act].done, FALSE, "Undo", G_CALLBACK(undo_clicked), j->editor);
    g_object_unref(j->editor);
    job_free(j);
}

void actions_cancel(GtkWidget *editor) {
    Job *j = g_object_get_data(G_OBJECT(editor), "notes-job");
    if (j) g_cancellable_cancel(j->cancel);
}

static char *translate_instructions(void) {
    const char *const *names = g_get_language_names();
    const char *code = "en";
    for (int i = 0; names[i]; i++)
        if (strlen(names[i]) >= 2 && !g_str_equal(names[i], "C") && !g_str_has_prefix(names[i], "C.")) {
            code = names[i];
            break;
        }
    g_autofree char *lang = g_strndup(code, strcspn(code, "_.@"));
    return g_strdup_printf("Translate the text into the language with the code '%s'. If it is already in that language, "
                           "translate it into English instead. Keep the Markdown formatting. Reply with only the "
                           "translation.", lang);
}

void actions_run(GtkWidget *editor, GtkWidget *toast, int act) {
    if (g_object_get_data(G_OBJECT(editor), "notes-job")) return;
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(editor));
    Job *j = g_new0(Job, 1);
    j->editor = g_object_ref(editor);
    j->toast = toast;
    j->act = (Act)act;
    j->start = 0;
    j->end = -1;
    GtkTextIter a, z;
    g_autofree char *text = NULL;
    if (acts[act].on_selection && gtk_text_buffer_get_selection_bounds(b, &a, &z)) {
        j->start = gtk_text_iter_get_offset(&a);
        j->end = gtk_text_iter_get_offset(&z);
        text = gtk_text_buffer_get_slice(b, &a, &z, TRUE);
    } else
        text = editor_get_text(editor);
    g_autofree char *trimmed = g_strstrip(g_strdup(text));
    if (!*trimmed) {
        toast_show(toast, "Write something first", FALSE, NULL, NULL, NULL);
        g_object_unref(j->editor);
        job_free(j);
        return;
    }
    j->cancel = g_cancellable_new();
    g_object_set_data(G_OBJECT(editor), "notes-job", j);
    toast_show(toast, acts[act].busy, TRUE, "Stop", G_CALLBACK(stop_clicked), editor);
    g_autofree char *translate = act == ACT_TRANSLATE ? translate_instructions() : NULL;
    agent_complete(translate ? translate : acts[act].system, text, j->cancel, replied, j);
}

typedef struct {
    GtkWidget *editor, *toast, *popover;
} AgentMenu;

static void act_clicked(GtkButton *b, AgentMenu *m) {
    gtk_popover_popdown(GTK_POPOVER(m->popover));
    actions_run(m->editor, m->toast, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "act")));
}

static GtkWidget *act_row(AgentMenu *m, Act act) {
    GtkWidget *b = gtk_button_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_container_add(GTK_CONTAINER(box), gtk_image_new_from_icon_name(acts[act].icon, GTK_ICON_SIZE_MENU));
    GtkWidget *l = gtk_label_new(acts[act].label);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_container_add(GTK_CONTAINER(box), l);
    gtk_container_add(GTK_CONTAINER(b), box);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "nt-style");
    g_object_set_data(G_OBJECT(b), "act", GINT_TO_POINTER(act));
    g_signal_connect(b, "clicked", G_CALLBACK(act_clicked), m);
    return b;
}

GtkWidget *agent_button_new(GtkWidget *editor, GtkWidget *toast) {
    AgentMenu *m = g_new0(AgentMenu, 1);
    m->editor = editor;
    m->toast = toast;
    GtkWidget *button = gtk_menu_button_new();
    g_object_set_data_full(G_OBJECT(button), "agent-menu", m, g_free);
    GtkIconTheme *theme = gtk_icon_theme_get_default();
    const char *icon = gtk_icon_theme_has_icon(theme, "stillo-agent-symbolic") ? "stillo-agent-symbolic" : "starred-symbolic";
    gtk_button_set_image(GTK_BUTTON(button), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(button, "Stillo Agent");
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "nt-tool");
    m->popover = gtk_popover_new(button);
    gtk_style_context_add_class(gtk_widget_get_style_context(m->popover), "nt-popover");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_SUMMARY));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_TASKS));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_TITLE));
    gtk_container_add(GTK_CONTAINER(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_REWRITE));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_PROOFREAD));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_SHORTER));
    gtk_container_add(GTK_CONTAINER(box), act_row(m, ACT_TRANSLATE));
    GtkWidget *hint = gtk_label_new("Rewrite, Proofread, Shorter and Translate work on\nthe selection, or the whole note.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_widget_set_margin_start(hint, 12);
    gtk_widget_set_margin_top(hint, 6);
    gtk_widget_set_margin_bottom(hint, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "nt-menu-hint");
    gtk_container_add(GTK_CONTAINER(box), hint);
    gtk_widget_show_all(box);
    gtk_container_add(GTK_CONTAINER(m->popover), box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(button), m->popover);
    return button;
}
