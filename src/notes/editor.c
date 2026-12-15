/* The note editor: a GtkTextView over the note's Markdown that styles it as you type.
 *
 * The text stays plain Markdown, so files remain readable anywhere and sync as text. Headings are larger,
 * emphasis markers are dimmed, and list prefixes are hidden and drawn instead: a round checkbox for "- [ ]",
 * a dot for "- ", a bar for "> ". Return continues a list, Backspace at its start ends it, Tab indents it.
 * GTK 3's text buffer has no undo, so the editor keeps its own, grouped by user action and by word. */
#include "notes.h"
#include <math.h>
#include <string.h>

#define MAX_LEVEL 6
#define COLUMN 720   /* widest text column */

typedef struct {
    gboolean insert;
    int offset;
    char *text;
    guint group;
} Op;

typedef struct {
    GPtrArray *undo, *redo; /* Op* */
    guint group, depth;
    gboolean fresh, quiet;  /* a new group starts; edits are not recorded */
    gint64 last_typed;
    guint restyle_id;
    char *query, *date, *placeholder;
    double scale;
    GtkCssProvider *font;
    GtkTextMark *dict_start, *dict_end;
    GList *pending; /* phrases waiting for Whisper, drawn dimmed */
    gboolean fixing_cursor;
    int margin, last_offset;
} Editor;

typedef struct {
    GtkTextMark *start, *end;
    char *text; /* as inserted, to know it was not edited since */
} Pending;

static Editor *ed(GtkWidget *view) { return g_object_get_data(G_OBJECT(view), "notes-editor"); }

static void op_free(Op *op) {
    g_free(op->text);
    g_free(op);
}

/* ---------------------------------------------------------------- reading a line */

typedef enum { PREFIX_NONE, PREFIX_CHECK, PREFIX_BULLET, PREFIX_NUMBER, PREFIX_QUOTE, PREFIX_HEADING } PrefixKind;
typedef struct {
    PrefixKind kind;
    int level;     /* list depth, from leading spaces */
    int chars;     /* characters of the prefix, leading spaces included */
    int indent;    /* leading spaces */
    gboolean done; /* a ticked checkbox */
    int number;
    int heading;   /* 1..3 */
} Prefix;

static Prefix read_prefix(const char *line) {
    Prefix p = {0};
    const char *s = line;
    while (*s == ' ') s++;
    p.indent = (int)(s - line);
    p.level = MIN(p.indent / 2, MAX_LEVEL - 1);
    if ((s[0] == '-' || s[0] == '*' || s[0] == '+') && s[1] == ' ') {
        if (s[2] == '[' && (s[3] == ' ' || s[3] == 'x' || s[3] == 'X') && s[4] == ']' && (s[5] == ' ' || s[5] == 0 || s[5] == '\n')) {
            p.kind = PREFIX_CHECK;
            p.done = s[3] != ' ';
            p.chars = p.indent + (s[5] == ' ' ? 6 : 5);
        } else {
            p.kind = PREFIX_BULLET;
            p.chars = p.indent + 2;
        }
        return p;
    }
    if (g_ascii_isdigit(s[0])) {
        const char *d = s;
        while (g_ascii_isdigit(*d)) d++;
        if ((*d == '.' || *d == ')') && d[1] == ' ' && d - s < 6) {
            p.kind = PREFIX_NUMBER;
            p.number = atoi(s);
            p.chars = p.indent + (int)(d - s) + 2;
            return p;
        }
    }
    if (p.indent == 0 && s[0] == '>') {
        p.kind = PREFIX_QUOTE;
        p.chars = s[1] == ' ' ? 2 : 1;
        return p;
    }
    if (p.indent == 0 && s[0] == '#') {
        int n = 0;
        while (s[n] == '#') n++;
        if (n <= 6 && s[n] == ' ') {
            p.kind = PREFIX_HEADING;
            p.heading = MIN(n, 3);
            p.chars = n + 1;
        }
    }
    return p;
}

static char *line_text(GtkTextBuffer *b, int line) {
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line(b, &a, line);
    z = a;
    if (!gtk_text_iter_ends_line(&z)) gtk_text_iter_forward_to_line_end(&z);
    return gtk_text_buffer_get_slice(b, &a, &z, TRUE);
}

/* ---------------------------------------------------------------- styling */

static void make_tags(GtkWidget *view) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    gtk_text_buffer_create_tag(b, "title", "weight", PANGO_WEIGHT_BOLD, "scale", 1.55, "pixels-below-lines", 6, NULL);
    gtk_text_buffer_create_tag(b, "h1", "weight", PANGO_WEIGHT_BOLD, "scale", 1.55, "pixels-above-lines", 10, "pixels-below-lines", 4, NULL);
    gtk_text_buffer_create_tag(b, "h2", "weight", PANGO_WEIGHT_BOLD, "scale", 1.28, "pixels-above-lines", 8, "pixels-below-lines", 2, NULL);
    gtk_text_buffer_create_tag(b, "h3", "weight", PANGO_WEIGHT_SEMIBOLD, "scale", 1.1, "pixels-above-lines", 6, NULL);
    gtk_text_buffer_create_tag(b, "bold", "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_text_buffer_create_tag(b, "italic", "style", PANGO_STYLE_ITALIC, NULL);
    gtk_text_buffer_create_tag(b, "strike", "strikethrough", TRUE, NULL);
    gtk_text_buffer_create_tag(b, "code", "family", "monospace", "scale", 0.92, NULL);
    gtk_text_buffer_create_tag(b, "codeblock", "family", "monospace", "scale", 0.92, NULL);
    gtk_text_buffer_create_tag(b, "quote", "style", PANGO_STYLE_ITALIC, NULL);
    gtk_text_buffer_create_tag(b, "marker", NULL);
    /* List prefixes stay in the text but are drawn transparent, so they keep their width: that width is the
     * room for the checkbox, dot or bar drawn over them, and the indent of nested items. (Invisible text and
     * margin tags would be tidier, but GTK 3 places the cursor and iter locations inconsistently with them.) */
    gtk_text_buffer_create_tag(b, "prefix", NULL);
    gtk_text_buffer_create_tag(b, "ghost", "family", "monospace", "scale", 0.62, NULL); /* "[ ]" as wide as "[x]" */
    gtk_text_buffer_create_tag(b, "ghost-wide", "letter-spacing", 7 * PANGO_SCALE, NULL);
    gtk_text_buffer_create_tag(b, "ghost-indent", "letter-spacing", 9 * PANGO_SCALE, NULL);
    gtk_text_buffer_create_tag(b, "done", NULL);
    gtk_text_buffer_create_tag(b, "link", "underline", PANGO_UNDERLINE_SINGLE, NULL);
    gtk_text_buffer_create_tag(b, "match", NULL);
    gtk_text_buffer_create_tag(b, "dictation", NULL);
    gtk_text_buffer_create_tag(b, "item", "pixels-above-lines", 2, "pixels-below-lines", 2, NULL);
}

/* Colours follow the theme: muted text is the ink at a lower alpha, highlights use the accent. */
static void update_colors(GtkWidget *view) {
    GtkTextTagTable *t = gtk_text_buffer_get_tag_table(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)));
    GdkRGBA ink;
    gtk_style_context_get_color(gtk_widget_get_style_context(view), gtk_widget_get_state_flags(view), &ink);
    gboolean dark = notes_dark();
    GdkRGBA muted = ink, faint = ink, accent, match, code_bg = ink;
    muted.alpha = 0.45;
    faint.alpha = 0.6;
    gdk_rgba_parse(&accent, dark ? "#0a84ff" : "#007aff");
    match = accent;
    match.alpha = dark ? 0.38 : 0.22;
    code_bg.alpha = 0.06;
    g_object_set(gtk_text_tag_table_lookup(t, "marker"), "foreground-rgba", &muted, NULL);
    GdkRGBA clear = {0, 0, 0, 0};
    g_object_set(gtk_text_tag_table_lookup(t, "ghost"), "foreground-rgba", &clear, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "ghost-wide"), "foreground-rgba", &clear, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "ghost-indent"), "foreground-rgba", &clear, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "done"), "foreground-rgba", &muted, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "quote"), "foreground-rgba", &faint, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "link"), "foreground-rgba", &accent, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "match"), "background-rgba", &match, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "dictation"), "foreground-rgba", &muted, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "code"), "background-rgba", &code_bg, NULL);
    g_object_set(gtk_text_tag_table_lookup(t, "codeblock"), "background-rgba", &code_bg, NULL);
}

static void tag_bytes(GtkTextBuffer *b, const char *tag, int line, int from, int to) {
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line_index(b, &a, line, from);
    gtk_text_buffer_get_iter_at_line_index(b, &z, line, to);
    gtk_text_buffer_apply_tag_by_name(b, tag, &a, &z);
}

static void tag_chars(GtkTextBuffer *b, const char *tag, int line, int from, int to) {
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line_offset(b, &a, line, from);
    gtk_text_buffer_get_iter_at_line_offset(b, &z, line, to);
    gtk_text_buffer_apply_tag_by_name(b, tag, &a, &z);
}

static void style_inline(GtkTextBuffer *b, int line, const char *text, int start_byte) {
    static GRegex *emph, *link;
    if (!emph) {
        emph = g_regex_new("(\\*\\*|__)(?=\\S)(.+?)(?<=\\S)\\1|(?<![*\\w])(\\*|_)(?=\\S)(.+?)(?<=\\S)\\3(?![*\\w])|"
                           "(~~)(?=\\S)(.+?)(?<=\\S)~~|(`)([^`]+)`", G_REGEX_OPTIMIZE, 0, NULL);
        link = g_regex_new("\\b(https?://|www\\.)[^\\s<>()\"]+[^\\s<>()\".,;:!?']", G_REGEX_OPTIMIZE | G_REGEX_CASELESS, 0, NULL);
    }
    GMatchInfo *m = NULL;
    g_regex_match_full(emph, text, -1, start_byte, 0, &m, NULL);
    while (g_match_info_matches(m)) {
        int s, e;
        g_match_info_fetch_pos(m, 0, &s, &e);
        int ms, me;
        const char *tag = NULL;
        int mlen = 0;
        if (g_match_info_fetch_pos(m, 1, &ms, &me) && ms >= 0) { tag = "bold"; mlen = 2; }
        else if (g_match_info_fetch_pos(m, 3, &ms, &me) && ms >= 0) { tag = "italic"; mlen = 1; }
        else if (g_match_info_fetch_pos(m, 5, &ms, &me) && ms >= 0) { tag = "strike"; mlen = 2; }
        else { tag = "code"; mlen = 1; }
        tag_bytes(b, tag, line, s + mlen, e - mlen);
        tag_bytes(b, "marker", line, s, s + mlen);
        tag_bytes(b, "marker", line, e - mlen, e);
        g_match_info_next(m, NULL);
    }
    g_match_info_free(m);
    g_regex_match_full(link, text, -1, start_byte, 0, &m, NULL);
    while (g_match_info_matches(m)) {
        int s, e;
        g_match_info_fetch_pos(m, 0, &s, &e);
        tag_bytes(b, "link", line, s, e);
        g_match_info_next(m, NULL);
    }
    g_match_info_free(m);
}

static void restyle(GtkWidget *view) {
    Editor *e = ed(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(b, &start, &end);
    /* Removing and applying tags is not an edit: undo never sees it. */
    GtkTextTagTable *table = gtk_text_buffer_get_tag_table(b);
    gtk_text_buffer_remove_all_tags(b, &start, &end);
    gboolean in_code = FALSE, title_done = FALSE;
    int lines = gtk_text_buffer_get_line_count(b);
    for (int i = 0; i < lines; i++) {
        g_autofree char *text = line_text(b, i);
        int nchars = (int)g_utf8_strlen(text, -1);
        if (g_str_has_prefix(text, "```")) {
            tag_chars(b, "codeblock", i, 0, nchars);
            tag_chars(b, "marker", i, 0, nchars);
            in_code = !in_code;
            title_done = TRUE;
            continue;
        }
        if (in_code) {
            tag_chars(b, "codeblock", i, 0, nchars);
            continue;
        }
        if (!*text) continue;
        Prefix p = read_prefix(text);
        if (!title_done) {
            title_done = TRUE;
            if (p.kind == PREFIX_NONE || p.kind == PREFIX_HEADING) {
                tag_chars(b, "title", i, 0, nchars);
                if (p.kind == PREFIX_HEADING) tag_chars(b, "marker", i, 0, p.chars);
                style_inline(b, i, text, p.chars);
                continue;
            }
        }
        switch (p.kind) {
        case PREFIX_HEADING: {
            char h[4] = {'h', (char)('0' + p.heading), 0};
            tag_chars(b, h, i, 0, nchars);
            tag_chars(b, "marker", i, 0, p.chars);
            break;
        }
        case PREFIX_CHECK:
        case PREFIX_BULLET:
            tag_chars(b, "item", i, 0, nchars);
            tag_chars(b, "prefix", i, 0, p.chars);
            tag_chars(b, "ghost-indent", i, 0, p.indent);
            tag_chars(b, p.kind == PREFIX_CHECK ? "ghost" : "ghost-wide", i, p.indent, p.chars);
            if (p.done) tag_chars(b, "done", i, p.chars, nchars);
            break;
        case PREFIX_NUMBER:
            tag_chars(b, "item", i, 0, nchars);
            tag_chars(b, "ghost-indent", i, 0, p.indent);
            tag_chars(b, "marker", i, p.indent, p.chars);
            break;
        case PREFIX_QUOTE:
            tag_chars(b, "quote", i, 0, nchars);
            tag_chars(b, "prefix", i, 0, p.chars);
            tag_chars(b, "ghost-wide", i, 0, p.chars);
            break;
        default:
            if (g_str_equal(text, "---") || g_str_equal(text, "***")) tag_chars(b, "marker", i, 0, nchars);
            break;
        }
        int start_byte = (int)(g_utf8_offset_to_pointer(text, p.chars) - text);
        style_inline(b, i, text, start_byte);
    }
    if (e->query && *e->query) {
        GtkTextIter it = start, ms, me;
        gtk_text_buffer_get_start_iter(b, &it);
        while (gtk_text_iter_forward_search(&it, e->query, GTK_TEXT_SEARCH_CASE_INSENSITIVE | GTK_TEXT_SEARCH_TEXT_ONLY,
                                            &ms, &me, NULL)) {
            gtk_text_buffer_apply_tag_by_name(b, "match", &ms, &me);
            it = me;
        }
    }
    for (GList *l = e->pending; l; l = l->next) {
        Pending *p = l->data;
        GtkTextIter a, z;
        gtk_text_buffer_get_iter_at_mark(b, &a, p->start);
        gtk_text_buffer_get_iter_at_mark(b, &z, p->end);
        gtk_text_buffer_apply_tag(b, gtk_text_tag_table_lookup(table, "dictation"), &a, &z);
    }
    if (e->dict_start) {
        GtkTextIter a, z;
        gtk_text_buffer_get_iter_at_mark(b, &a, e->dict_start);
        gtk_text_buffer_get_iter_at_mark(b, &z, e->dict_end);
        gtk_text_buffer_apply_tag(b, gtk_text_tag_table_lookup(table, "dictation"), &a, &z);
    }
    gtk_widget_queue_draw(view);
}

static gboolean restyle_idle(gpointer view) {
    ed(view)->restyle_id = 0;
    restyle(view);
    return G_SOURCE_REMOVE;
}

static void queue_restyle(GtkWidget *view) {
    Editor *e = ed(view);
    if (!e->restyle_id) e->restyle_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE + 15, restyle_idle, view, NULL);
}

/* ---------------------------------------------------------------- drawing checkboxes, bullets and bars */

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}


static int hidden_chars(const Prefix *p) {
    if (p->kind == PREFIX_CHECK || p->kind == PREFIX_BULLET || p->kind == PREFIX_QUOTE) return p->chars;
    return 0;
}

/* Is this line's prefix really hidden (not inside a code block, and styled already)? */
static gboolean prefix_hidden(GtkTextBuffer *b, int line) {
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_line(b, &it, line);
    GtkTextTag *hidden = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(b), "prefix");
    return gtk_text_iter_has_tag(&it, hidden);
}

/* The first visible character of a list line, in buffer coordinates. */
static void first_char_rect(GtkTextView *tv, int line, int offset, GdkRectangle *r) {
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_line_offset(gtk_text_view_get_buffer(tv), &it, line, offset);
    gtk_text_view_get_iter_location(tv, &it, r);
}

static void accent_color(GdkRGBA *c) { gdk_rgba_parse(c, notes_dark() ? "#0a84ff" : "#007aff"); }

static gboolean draw_after(GtkWidget *view, cairo_t *cr, gpointer unused) {
    (void)unused;
    GtkTextView *tv = GTK_TEXT_VIEW(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(tv);
    Editor *e = ed(view);
    GdkRGBA ink, accent;
    gtk_style_context_get_color(gtk_widget_get_style_context(view), gtk_widget_get_state_flags(view), &ink);
    accent_color(&accent);
    GdkRectangle vis;
    gtk_text_view_get_visible_rect(tv, &vis);
    /* The date above the note, as Notes on a Mac shows it. */
    if (e->date && *e->date) {
        GtkTextIter first;
        gtk_text_buffer_get_start_iter(b, &first);
        int y, h, wx, wy;
        gtk_text_view_get_line_yrange(tv, &first, &y, &h);
        gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, 0, y, &wx, &wy);
        PangoLayout *layout = gtk_widget_create_pango_layout(view, e->date);
        PangoFontDescription *font = pango_font_description_copy(pango_context_get_font_description(pango_layout_get_context(layout)));
        pango_font_description_set_size(font, (int)(pango_font_description_get_size(font) * 0.78));
        pango_layout_set_font_description(layout, font);
        pango_font_description_free(font);
        int lw, lh;
        pango_layout_get_pixel_size(layout, &lw, &lh);
        cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.42);
        cairo_move_to(cr, (gtk_widget_get_allocated_width(view) - lw) / 2.0, wy - lh - 18);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }
    if (e->placeholder && gtk_text_buffer_get_char_count(b) == 0) {
        GtkTextIter first;
        gtk_text_buffer_get_start_iter(b, &first);
        GdkRectangle r;
        gtk_text_view_get_iter_location(tv, &first, &r);
        int wx, wy;
        gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, r.x, r.y, &wx, &wy);
        PangoLayout *layout = gtk_widget_create_pango_layout(view, e->placeholder);
        cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.35);
        cairo_move_to(cr, wx + 1, wy);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }
    GtkTextIter it;
    gtk_text_view_get_line_at_y(tv, &it, vis.y, NULL);
    for (;;) {
        int y, h;
        gtk_text_view_get_line_yrange(tv, &it, &y, &h);
        if (y > vis.y + vis.height) break;
        int line = gtk_text_iter_get_line(&it);
        g_autofree char *text = line_text(b, line);
        Prefix p = read_prefix(text);
        if ((p.kind == PREFIX_CHECK || p.kind == PREFIX_BULLET || p.kind == PREFIX_QUOTE) && prefix_hidden(b, line)) {
            GdkRectangle r, r0;
            first_char_rect(tv, line, p.chars, &r);
            first_char_rect(tv, line, p.kind == PREFIX_QUOTE ? 0 : p.indent, &r0);
            int wx, wy, ly, wx0;
            gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, r.x, r.y, &wx, &wy);
            gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, r0.x, r0.y, &wx0, NULL);
            double mid = (wx0 + wx) / 2.0 - 1;
            gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, 0, y, NULL, &ly);
            double cy = wy + r.height / 2.0;
            if (p.kind == PREFIX_CHECK) {
                double rad = CLAMP(r.height * 0.36, 6.5, 11.0), cx = mid;
                cairo_new_path(cr);
                cairo_arc(cr, cx, cy, rad, 0, 2 * G_PI);
                if (p.done) {
                    gdk_cairo_set_source_rgba(cr, &accent);
                    cairo_fill(cr);
                    cairo_set_source_rgb(cr, 1, 1, 1);
                    cairo_set_line_width(cr, rad * 0.24);
                    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                    cairo_move_to(cr, cx - rad * 0.45, cy + rad * 0.02);
                    cairo_line_to(cr, cx - rad * 0.1, cy + rad * 0.38);
                    cairo_line_to(cr, cx + rad * 0.5, cy - rad * 0.34);
                    cairo_stroke(cr);
                } else {
                    cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.38);
                    cairo_set_line_width(cr, 1.4);
                    cairo_stroke(cr);
                }
            } else if (p.kind == PREFIX_BULLET) {
                double cx = mid, rad = CLAMP(r.height * 0.12, 2.2, 3.6);
                cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.78);
                cairo_new_path(cr);
                if (p.level % 2 == 0) {
                    cairo_arc(cr, cx, cy, rad, 0, 2 * G_PI);
                    cairo_fill(cr);
                } else {
                    cairo_arc(cr, cx, cy, rad - 0.5, 0, 2 * G_PI);
                    cairo_set_line_width(cr, 1.2);
                    cairo_stroke(cr);
                }
            } else {
                cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.55);
                rounded(cr, wx0 + 2, ly + 1, 3, h - 2, 1.5);
                cairo_fill(cr);
            }
        }
        if (!gtk_text_iter_forward_line(&it)) break;
    }
    return FALSE;
}

/* ---------------------------------------------------------------- undo */

static void on_begin(GtkTextBuffer *b, Editor *e) {
    (void)b;
    if (e->depth++ == 0) e->fresh = TRUE;
}

static void on_end(GtkTextBuffer *b, Editor *e) {
    (void)b;
    if (e->depth > 0) e->depth--;
}

static gboolean last_typed_char;

static void record(Editor *e, gboolean insert, int offset, const char *text) {
    if (e->quiet || !*text) return;
    g_ptr_array_set_size(e->redo, 0);
    Op *last = e->undo->len ? e->undo->pdata[e->undo->len - 1] : NULL;
    gboolean typed = insert && g_utf8_strlen(text, -1) == 1 && !g_unichar_isspace(g_utf8_get_char(text));
    gint64 now = g_get_monotonic_time();
    if (e->fresh || e->depth == 0) {
        gboolean merge = typed && last_typed_char && last && last->insert && last->group == e->group &&
                         offset == last->offset + g_utf8_strlen(last->text, -1) && now - e->last_typed < 1500000;
        e->fresh = FALSE;
        if (merge) {
            char *joined = g_strconcat(last->text, text, NULL);
            g_free(last->text);
            last->text = joined;
            e->last_typed = now;
            return;
        }
        e->group++;
    }
    Op *op = g_new0(Op, 1);
    op->insert = insert;
    op->offset = offset;
    op->text = g_strdup(text);
    op->group = e->group;
    g_ptr_array_add(e->undo, op);
    last_typed_char = typed;
    e->last_typed = now;
    if (e->undo->len > 4000) g_ptr_array_remove_range(e->undo, 0, 1000);
}

static void on_insert(GtkTextBuffer *b, GtkTextIter *at, char *text, int len, Editor *e) {
    (void)b;
    g_autofree char *t = g_strndup(text, len);
    record(e, TRUE, gtk_text_iter_get_offset(at), t);
}

static void on_delete(GtkTextBuffer *b, GtkTextIter *a, GtkTextIter *z, Editor *e) {
    g_autofree char *t = gtk_text_buffer_get_slice(b, a, z, TRUE);
    record(e, FALSE, MIN(gtk_text_iter_get_offset(a), gtk_text_iter_get_offset(z)), t);
}

/* Moves one group from one stack to the other, undoing (invert) or redoing it. */
static void replay(GtkWidget *view, GPtrArray *from, GPtrArray *to, gboolean invert) {
    Editor *e = ed(view);
    if (!from->len) return;
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    guint group = ((Op *)from->pdata[from->len - 1])->group;
    e->quiet = TRUE;
    int cursor = -1;
    while (from->len && ((Op *)from->pdata[from->len - 1])->group == group) {
        Op *op = g_ptr_array_steal_index(from, from->len - 1);
        gboolean add = op->insert != invert;
        GtkTextIter a, z;
        gtk_text_buffer_get_iter_at_offset(b, &a, op->offset);
        if (add) {
            gtk_text_buffer_insert(b, &a, op->text, -1);
            cursor = op->offset + (int)g_utf8_strlen(op->text, -1);
        } else {
            gtk_text_buffer_get_iter_at_offset(b, &z, op->offset + (int)g_utf8_strlen(op->text, -1));
            gtk_text_buffer_delete(b, &a, &z);
            cursor = op->offset;
        }
        g_ptr_array_add(to, op);
    }
    e->quiet = FALSE;
    e->fresh = TRUE;
    last_typed_char = FALSE;
    if (cursor >= 0) {
        GtkTextIter c;
        gtk_text_buffer_get_iter_at_offset(b, &c, cursor);
        gtk_text_buffer_place_cursor(b, &c);
        gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view), gtk_text_buffer_get_insert(b));
    }
}

void editor_undo(GtkWidget *view) { replay(view, ed(view)->undo, ed(view)->redo, TRUE); }
void editor_redo(GtkWidget *view) { replay(view, ed(view)->redo, ed(view)->undo, FALSE); }

void editor_begin_action(GtkWidget *view) {
    gtk_text_buffer_begin_user_action(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)));
}

void editor_end_action(GtkWidget *view) {
    gtk_text_buffer_end_user_action(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)));
    last_typed_char = FALSE;
}

/* ---------------------------------------------------------------- editing helpers */

static void replace_chars(GtkTextBuffer *b, int line, int from, int to, const char *with) {
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line_offset(b, &a, line, from);
    gtk_text_buffer_get_iter_at_line_offset(b, &z, line, to);
    if (from != to) gtk_text_buffer_delete(b, &a, &z);
    if (with && *with) gtk_text_buffer_insert(b, &a, with, -1);
}

static gboolean sort_checked = TRUE;

void editor_set_sort_checked(gboolean on) { sort_checked = on; }

static int line_count(GtkTextBuffer *b) { return gtk_text_buffer_get_line_count(b); }

/* Moves a whole line (with its newline) so that it becomes line `to` (counted before the move). */
static int move_line(GtkTextBuffer *b, int from, int to) {
    if (from == to) return from;
    int last = line_count(b) - 1;
    g_autofree char *text = line_text(b, from);
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line(b, &a, from);
    if (from < last) {
        gtk_text_buffer_get_iter_at_line(b, &z, from + 1);
    } else { /* the last line: take the newline before it */
        gtk_text_buffer_get_end_iter(b, &z);
        gtk_text_iter_backward_char(&a);
    }
    gtk_text_buffer_delete(b, &a, &z);
    if (to > from) to--;
    int lines = line_count(b);
    GtkTextIter at;
    if (to >= lines) {
        gtk_text_buffer_get_end_iter(b, &at);
        g_autofree char *with = g_strconcat("\n", text, NULL);
        gtk_text_buffer_insert(b, &at, with, -1);
        return lines;
    }
    gtk_text_buffer_get_iter_at_line(b, &at, to);
    g_autofree char *with = g_strconcat(text, "\n", NULL);
    gtk_text_buffer_insert(b, &at, with, -1);
    return to;
}

/* Checked items go to the bottom of their list, as in Apple Notes; unchecked ones come back above the checked. */
static int sort_item(GtkTextBuffer *b, int line) {
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    int first = line, last = line;
    for (int l = line - 1; l >= 0; l--) {
        g_autofree char *t = line_text(b, l);
        Prefix q = read_prefix(t);
        if (q.kind != PREFIX_CHECK || q.indent != p.indent) break;
        first = l;
    }
    for (int l = line + 1; l < line_count(b); l++) {
        g_autofree char *t = line_text(b, l);
        Prefix q = read_prefix(t);
        if (q.kind != PREFIX_CHECK || q.indent != p.indent) break;
        last = l;
    }
    if (p.done) {
        /* below the last unchecked item */
        int to = line;
        for (int l = line + 1; l <= last; l++) {
            g_autofree char *t = line_text(b, l);
            if (!read_prefix(t).done) to = l;
        }
        return to != line ? move_line(b, line, to + 1) : line;
    } else {
        /* right after the last unchecked item above it */
        int to = first;
        for (int l = first; l < line; l++) {
            g_autofree char *t = line_text(b, l);
            if (!read_prefix(t).done) to = l + 1;
        }
        return to != line ? move_line(b, line, to) : line;
    }
}

static void toggle_check(GtkWidget *view, int line) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    if (p.kind != PREFIX_CHECK) return;
    editor_begin_action(view);
    replace_chars(b, line, p.indent + 3, p.indent + 4, p.done ? " " : "x");
    if (sort_checked) {
        /* keep the cursor where it was, not on the moved item */
        GtkTextIter cur;
        gtk_text_buffer_get_iter_at_mark(b, &cur, gtk_text_buffer_get_insert(b));
        gboolean on_line = gtk_text_iter_get_line(&cur) == line;
        GtkTextMark *keep = gtk_text_buffer_create_mark(b, NULL, &cur, FALSE);
        int now = sort_item(b, line);
        if (on_line) {
            gtk_text_buffer_get_iter_at_line(b, &cur, now);
            if (!gtk_text_iter_ends_line(&cur)) gtk_text_iter_forward_to_line_end(&cur);
        } else
            gtk_text_buffer_get_iter_at_mark(b, &cur, keep);
        gtk_text_buffer_place_cursor(b, &cur);
        gtk_text_buffer_delete_mark(b, keep);
    }
    editor_end_action(view);
}

/* Alt+Up / Alt+Down: move the line (or the selected lines) up or down, to reorder a list. */
static gboolean move_lines(GtkWidget *view, int dir) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter s, e;
    gtk_text_buffer_get_selection_bounds(b, &s, &e);
    int first = gtk_text_iter_get_line(&s), last = gtk_text_iter_get_line(&e);
    if (last > first && gtk_text_iter_starts_line(&e)) last--;
    int so = gtk_text_iter_get_line_offset(&s), eo = gtk_text_iter_get_line_offset(&e);
    gboolean sel = gtk_text_buffer_get_has_selection(b);
    if ((dir < 0 && first == 0) || (dir > 0 && last >= line_count(b) - 1)) return TRUE;
    editor_begin_action(view);
    if (dir < 0) move_line(b, first - 1, last + 1);
    else move_line(b, last + 1, first);
    editor_end_action(view);
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_line_offset(b, &a, first + dir, 0);
    gtk_text_iter_set_line_offset(&a, MIN(so, gtk_text_iter_get_chars_in_line(&a)));
    if (sel) {
        gtk_text_buffer_get_iter_at_line(b, &z, gtk_text_iter_get_line(&e) + dir);
        gtk_text_iter_set_line_offset(&z, MIN(eo, gtk_text_iter_get_chars_in_line(&z)));
        gtk_text_buffer_select_range(b, &z, &a);
    } else
        gtk_text_buffer_place_cursor(b, &a);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view), gtk_text_buffer_get_insert(b));
    return TRUE;
}

static void lines_of_selection(GtkTextBuffer *b, int *first, int *last) {
    GtkTextIter a, z;
    gtk_text_buffer_get_selection_bounds(b, &a, &z);
    *first = gtk_text_iter_get_line(&a);
    *last = gtk_text_iter_get_line(&z);
    if (*last > *first && gtk_text_iter_starts_line(&z)) (*last)--;
}

void editor_line_style(GtkWidget *view, LineStyle style) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    int first, last;
    lines_of_selection(b, &first, &last);
    editor_begin_action(view);
    if (style == LINE_CODE) {
        GtkTextIter a, z;
        gtk_text_buffer_get_iter_at_line(b, &z, last);
        if (!gtk_text_iter_ends_line(&z)) gtk_text_iter_forward_to_line_end(&z);
        gtk_text_buffer_insert(b, &z, "\n```", -1);
        gtk_text_buffer_get_iter_at_line(b, &a, first);
        gtk_text_buffer_insert(b, &a, "```\n", -1);
        editor_end_action(view);
        return;
    }
    int number = 1;
    for (int line = first; line <= last; line++) {
        g_autofree char *text = line_text(b, line);
        Prefix p = read_prefix(text);
        int keep_indent = (style == LINE_BULLET || style == LINE_NUMBERED || style == LINE_CHECK) ? p.indent : 0;
        g_autofree char *spaces = g_strnfill(keep_indent, ' ');
        g_autofree char *prefix = NULL;
        switch (style) {
        case LINE_TITLE: prefix = g_strdup("# "); break;
        case LINE_HEADING: prefix = g_strdup("## "); break;
        case LINE_SUBHEADING: prefix = g_strdup("### "); break;
        case LINE_BULLET: prefix = g_strconcat(spaces, "- ", NULL); break;
        case LINE_NUMBERED: prefix = g_strdup_printf("%s%d. ", spaces, number++); break;
        case LINE_CHECK: prefix = g_strconcat(spaces, p.kind == PREFIX_CHECK && p.done ? "- [x] " : "- [ ] ", NULL); break;
        case LINE_QUOTE: prefix = g_strdup("> "); break;
        default: prefix = g_strdup(""); break;
        }
        replace_chars(b, line, 0, p.kind == PREFIX_NONE ? 0 : p.chars, prefix);
    }
    editor_end_action(view);
}

void editor_toggle_check_list(GtkWidget *view) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    int first, last;
    lines_of_selection(b, &first, &last);
    gboolean all = TRUE;
    for (int line = first; line <= last && all; line++) {
        g_autofree char *text = line_text(b, line);
        all = read_prefix(text).kind == PREFIX_CHECK;
    }
    editor_line_style(view, all ? LINE_BODY : LINE_CHECK);
}

void editor_wrap(GtkWidget *view, const char *marker) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter a, z;
    int n = (int)strlen(marker);
    editor_begin_action(view);
    if (gtk_text_buffer_get_selection_bounds(b, &a, &z)) {
        int s = gtk_text_iter_get_offset(&a), t = gtk_text_iter_get_offset(&z);
        GtkTextIter before = a, after = z;
        gboolean wrapped = gtk_text_iter_backward_chars(&before, n) && gtk_text_iter_forward_chars(&after, n);
        g_autofree char *pre = wrapped ? gtk_text_buffer_get_slice(b, &before, &a, TRUE) : NULL;
        g_autofree char *post = wrapped ? gtk_text_buffer_get_slice(b, &z, &after, TRUE) : NULL;
        if (wrapped && g_strcmp0(pre, marker) == 0 && g_strcmp0(post, marker) == 0) {
            gtk_text_buffer_delete(b, &z, &after);
            gtk_text_buffer_get_iter_at_offset(b, &a, s - n);
            gtk_text_buffer_get_iter_at_offset(b, &z, s);
            gtk_text_buffer_delete(b, &a, &z);
            gtk_text_buffer_get_iter_at_offset(b, &a, s - n);
            gtk_text_buffer_get_iter_at_offset(b, &z, t - n);
        } else {
            gtk_text_buffer_insert(b, &z, marker, -1);
            gtk_text_buffer_get_iter_at_offset(b, &a, s);
            gtk_text_buffer_insert(b, &a, marker, -1);
            gtk_text_buffer_get_iter_at_offset(b, &a, s + n);
            gtk_text_buffer_get_iter_at_offset(b, &z, t + n);
        }
        gtk_text_buffer_select_range(b, &a, &z);
    } else {
        gtk_text_buffer_get_iter_at_mark(b, &a, gtk_text_buffer_get_insert(b));
        int s = gtk_text_iter_get_offset(&a);
        g_autofree char *pair = g_strconcat(marker, marker, NULL);
        gtk_text_buffer_insert(b, &a, pair, -1);
        gtk_text_buffer_get_iter_at_offset(b, &a, s + n);
        gtk_text_buffer_place_cursor(b, &a);
    }
    editor_end_action(view);
}

/* ---------------------------------------------------------------- keys, clicks and the cursor */

static gboolean in_code(GtkTextBuffer *b, int line) {
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_line(b, &it, line);
    return gtk_text_iter_has_tag(&it, gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(b), "codeblock"));
}

static gboolean handle_return(GtkWidget *view) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    if (gtk_text_buffer_get_has_selection(b)) return FALSE;
    GtkTextIter ins;
    gtk_text_buffer_get_iter_at_mark(b, &ins, gtk_text_buffer_get_insert(b));
    int line = gtk_text_iter_get_line(&ins), off = gtk_text_iter_get_line_offset(&ins);
    if (in_code(b, line)) return FALSE;
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    if (p.kind == PREFIX_NONE || p.kind == PREFIX_HEADING || off < p.chars) return FALSE;
    editor_begin_action(view);
    if ((int)g_utf8_strlen(text, -1) == p.chars) {
        /* Return on an empty item ends the list (or steps out one level). */
        if (p.indent >= 2 && p.kind != PREFIX_QUOTE) replace_chars(b, line, 0, 2, NULL);
        else replace_chars(b, line, 0, p.chars, NULL);
    } else {
        g_autofree char *spaces = g_strnfill(p.indent, ' ');
        g_autofree char *next = p.kind == PREFIX_CHECK ? g_strconcat("\n", spaces, "- [ ] ", NULL) :
                                p.kind == PREFIX_BULLET ? g_strdup_printf("\n%s%c ", spaces, text[p.indent]) :
                                p.kind == PREFIX_NUMBER ? g_strdup_printf("\n%s%d. ", spaces, p.number + 1) :
                                g_strdup("\n> ");
        gtk_text_buffer_insert(b, &ins, next, -1);
    }
    editor_end_action(view);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view), gtk_text_buffer_get_insert(b));
    return TRUE;
}

static gboolean handle_backspace(GtkWidget *view) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    if (gtk_text_buffer_get_has_selection(b)) return FALSE;
    GtkTextIter ins;
    gtk_text_buffer_get_iter_at_mark(b, &ins, gtk_text_buffer_get_insert(b));
    int line = gtk_text_iter_get_line(&ins), off = gtk_text_iter_get_line_offset(&ins);
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    if (!hidden_chars(&p) || off != p.chars || !prefix_hidden(b, line)) return FALSE;
    editor_begin_action(view);
    if (p.indent >= 2) replace_chars(b, line, 0, 2, NULL);
    else replace_chars(b, line, 0, p.chars, NULL);
    editor_end_action(view);
    return TRUE;
}

static gboolean handle_tab(GtkWidget *view, gboolean out) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    int first, last;
    lines_of_selection(b, &first, &last);
    g_autofree char *text = line_text(b, first);
    Prefix p = read_prefix(text);
    if (p.kind != PREFIX_CHECK && p.kind != PREFIX_BULLET && p.kind != PREFIX_NUMBER) return out;
    editor_begin_action(view);
    for (int line = first; line <= last; line++) {
        g_autofree char *t = line_text(b, line);
        Prefix q = read_prefix(t);
        if (out) replace_chars(b, line, 0, MIN(2, q.indent), NULL);
        else if (q.level < MAX_LEVEL - 1) replace_chars(b, line, 0, 0, "  ");
    }
    editor_end_action(view);
    return TRUE;
}

static gboolean key_press(GtkWidget *view, GdkEventKey *ev, gpointer unused) {
    (void)unused;
    guint mods = ev->state & gtk_accelerator_get_default_mod_mask();
    guint key = gdk_keyval_to_lower(ev->keyval);
    if (mods == GDK_CONTROL_MASK) {
        switch (key) {
        case GDK_KEY_z: editor_undo(view); return TRUE;
        case GDK_KEY_y: editor_redo(view); return TRUE;
        case GDK_KEY_b: editor_wrap(view, "**"); return TRUE;
        case GDK_KEY_i: editor_wrap(view, "*"); return TRUE;
        default: break;
        }
    }
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        switch (key) {
        case GDK_KEY_z: editor_redo(view); return TRUE;
        case GDK_KEY_l: editor_toggle_check_list(view); return TRUE;
        case GDK_KEY_x: editor_wrap(view, "~~"); return TRUE;
        case GDK_KEY_c: editor_wrap(view, "`"); return FALSE; /* Ctrl+Shift+C stays copy where apps use it */
        default: break;
        }
    }
    if (mods == GDK_MOD1_MASK && (ev->keyval == GDK_KEY_Up || ev->keyval == GDK_KEY_KP_Up)) return move_lines(view, -1);
    if (mods == GDK_MOD1_MASK && (ev->keyval == GDK_KEY_Down || ev->keyval == GDK_KEY_KP_Down)) return move_lines(view, 1);
    if ((ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter) && mods == 0) return handle_return(view);
    if (ev->keyval == GDK_KEY_BackSpace && mods == 0) return handle_backspace(view);
    if (ev->keyval == GDK_KEY_Tab && mods == 0) return handle_tab(view, FALSE);
    if (ev->keyval == GDK_KEY_ISO_Left_Tab) return handle_tab(view, TRUE);
    return FALSE;
}

static gboolean button_press(GtkWidget *view, GdkEventButton *ev, gpointer unused) {
    (void)unused;
    if (ev->button != GDK_BUTTON_PRIMARY || ev->type != GDK_BUTTON_PRESS) return FALSE;
    GtkTextView *tv = GTK_TEXT_VIEW(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(tv);
    GtkTextWindowType type = gtk_text_view_get_window_type(tv, ev->window);
    if (type == GTK_TEXT_WINDOW_PRIVATE) type = GTK_TEXT_WINDOW_TEXT;
    int bx, by;
    gtk_text_view_window_to_buffer_coords(tv, type, (int)ev->x, (int)ev->y, &bx, &by);
    GtkTextIter it;
    gtk_text_view_get_line_at_y(tv, &it, by, NULL);
    int line = gtk_text_iter_get_line(&it);
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    if (p.kind == PREFIX_CHECK && prefix_hidden(b, line)) {
        GdkRectangle r, r0;
        first_char_rect(tv, line, p.chars, &r);
        first_char_rect(tv, line, p.indent, &r0);
        if (bx >= r0.x - 4 && bx <= r.x && by >= r.y - 3 && by <= r.y + r.height + 3) {
            toggle_check(view, line);
            return TRUE;
        }
    }
    if (ev->state & GDK_CONTROL_MASK) {
        GtkTextIter at;
        gtk_text_view_get_iter_at_location(tv, &at, bx, by);
        GtkTextTag *link = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(b), "link");
        if (gtk_text_iter_has_tag(&at, link)) {
            GtkTextIter a = at, z = at;
            if (!gtk_text_iter_starts_tag(&a, link)) gtk_text_iter_backward_to_tag_toggle(&a, link);
            gtk_text_iter_forward_to_tag_toggle(&z, link);
            g_autofree char *uri = gtk_text_buffer_get_slice(b, &a, &z, TRUE);
            g_autofree char *full = g_str_has_prefix(uri, "www.") ? g_strconcat("https://", uri, NULL) : g_strdup(uri);
            gtk_show_uri_on_window(GTK_WINDOW(gtk_widget_get_toplevel(view)), full, ev->time, NULL);
            return TRUE;
        }
    }
    return FALSE;
}

/* The cursor never rests inside a hidden list prefix: typing there would break the item. */
static void mark_set(GtkTextBuffer *b, GtkTextIter *loc, GtkTextMark *mark, GtkWidget *view) {
    Editor *e = ed(view);
    if (e->fixing_cursor || mark != gtk_text_buffer_get_insert(b) || gtk_text_buffer_get_has_selection(b)) return;
    int line = gtk_text_iter_get_line(loc), off = gtk_text_iter_get_line_offset(loc);
    g_autofree char *text = line_text(b, line);
    Prefix p = read_prefix(text);
    int hidden = hidden_chars(&p);
    if (!hidden || off >= hidden || !prefix_hidden(b, line)) {
        e->last_offset = gtk_text_iter_get_offset(loc);
        return;
    }
    GtkTextIter to;
    gtk_text_buffer_get_iter_at_line_offset(b, &to, line, hidden);
    /* Moving left out of an item goes on to the line before, not back to the item's start. */
    if (gtk_text_iter_get_offset(loc) < e->last_offset && e->last_offset == gtk_text_iter_get_offset(&to) && line > 0) {
        gtk_text_buffer_get_iter_at_line(b, &to, line - 1);
        if (!gtk_text_iter_ends_line(&to)) gtk_text_iter_forward_to_line_end(&to);
    }
    e->fixing_cursor = TRUE;
    gtk_text_buffer_place_cursor(b, &to);
    e->fixing_cursor = FALSE;
    e->last_offset = gtk_text_iter_get_offset(&to);
}

static void changed(GtkTextBuffer *b, GtkWidget *view) {
    (void)b;
    queue_restyle(view);
}

/* A comfortable reading column, centred in wide windows. */
static void size_allocate(GtkWidget *view, GdkRectangle *a, gpointer unused) {
    (void)unused;
    Editor *e = ed(view);
    int m = MAX(28, (a->width - COLUMN) / 2);
    if (m == e->margin) return;
    e->margin = m;
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), m);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), m);
}

static void style_updated(GtkWidget *view, gpointer unused) {
    (void)unused;
    update_colors(view);
}

static void editor_free(gpointer data) {
    Editor *e = data;
    if (e->restyle_id) g_source_remove(e->restyle_id);
    g_ptr_array_unref(e->undo);
    g_ptr_array_unref(e->redo);
    g_free(e->query);
    g_free(e->date);
    g_free(e->placeholder);
    g_clear_object(&e->font);
    g_free(e);
}

GtkWidget *editor_new(void) {
    GtkWidget *view = gtk_text_view_new();
    Editor *e = g_new0(Editor, 1);
    e->undo = g_ptr_array_new_with_free_func((GDestroyNotify)op_free);
    e->redo = g_ptr_array_new_with_free_func((GDestroyNotify)op_free);
    e->scale = 1.0;
    e->font = gtk_css_provider_new();
    g_object_set_data_full(G_OBJECT(view), "notes-editor", e, editor_free);
    gtk_style_context_add_class(gtk_widget_get_style_context(view), "notes-editor");
    gtk_style_context_add_provider(gtk_widget_get_style_context(view), GTK_STYLE_PROVIDER(e->font),
                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    editor_set_scale(view, 1.0);
    GtkTextView *tv = GTK_TEXT_VIEW(view);
    gtk_text_view_set_wrap_mode(tv, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_top_margin(tv, 62);
    gtk_text_view_set_bottom_margin(tv, 120);
    gtk_text_view_set_left_margin(tv, 28);
    gtk_text_view_set_right_margin(tv, 28);
    gtk_text_view_set_pixels_below_lines(tv, 3);
    gtk_text_view_set_pixels_inside_wrap(tv, 2);
    make_tags(view);
    update_colors(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(tv);
    g_signal_connect(b, "begin-user-action", G_CALLBACK(on_begin), e);
    g_signal_connect(b, "end-user-action", G_CALLBACK(on_end), e);
    g_signal_connect(b, "insert-text", G_CALLBACK(on_insert), e);
    g_signal_connect(b, "delete-range", G_CALLBACK(on_delete), e);
    g_signal_connect(b, "changed", G_CALLBACK(changed), view);
    g_signal_connect(b, "mark-set", G_CALLBACK(mark_set), view);
    g_signal_connect(view, "key-press-event", G_CALLBACK(key_press), NULL);
    g_signal_connect(view, "button-press-event", G_CALLBACK(button_press), NULL);
    g_signal_connect_after(view, "draw", G_CALLBACK(draw_after), NULL);
    g_signal_connect(view, "size-allocate", G_CALLBACK(size_allocate), NULL);
    g_signal_connect(view, "style-updated", G_CALLBACK(style_updated), NULL);
    return view;
}

void editor_set_text(GtkWidget *view, const char *text) {
    Editor *e = ed(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    editor_dictation_end(view);
    e->quiet = TRUE;
    gtk_text_buffer_set_text(b, text ? text : "", -1);
    e->quiet = FALSE;
    g_ptr_array_set_size(e->undo, 0);
    g_ptr_array_set_size(e->redo, 0);
    GtkTextIter start;
    gtk_text_buffer_get_start_iter(b, &start);
    gtk_text_buffer_place_cursor(b, &start);
    if (e->restyle_id) {
        g_source_remove(e->restyle_id);
        e->restyle_id = 0;
    }
    restyle(view);
}

char *editor_get_text(GtkWidget *view) {
    Editor *e = ed(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter s, z;
    gtk_text_buffer_get_bounds(b, &s, &z);
    if (!e->dict_start) return gtk_text_buffer_get_text(b, &s, &z, TRUE);
    /* Words still being dictated are not part of the note yet. */
    GtkTextIter a, c;
    gtk_text_buffer_get_iter_at_mark(b, &a, e->dict_start);
    gtk_text_buffer_get_iter_at_mark(b, &c, e->dict_end);
    g_autofree char *head = gtk_text_buffer_get_text(b, &s, &a, TRUE);
    g_autofree char *tail = gtk_text_buffer_get_text(b, &c, &z, TRUE);
    return g_strconcat(head, tail, NULL);
}

void editor_set_highlight(GtkWidget *view, const char *query) {
    Editor *e = ed(view);
    g_free(e->query);
    e->query = query && *query ? g_strdup(query) : NULL;
    queue_restyle(view);
}

void editor_set_date(GtkWidget *view, const char *line) {
    Editor *e = ed(view);
    if (g_strcmp0(e->date, line) == 0) return;
    g_free(e->date);
    e->date = g_strdup(line);
    gtk_widget_queue_draw(view);
}

void editor_set_placeholder(GtkWidget *view, const char *text) {
    Editor *e = ed(view);
    g_free(e->placeholder);
    e->placeholder = g_strdup(text);
    gtk_widget_queue_draw(view);
}

void editor_set_scale(GtkWidget *view, double scale) {
    Editor *e = ed(view);
    e->scale = scale > 0.5 ? scale : 1.0;
    char size[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(size, sizeof size, "%.1f", 11.5 * e->scale); /* CSS wants a dot, whatever the locale */
    g_autofree char *css = g_strdup_printf("textview.notes-editor { font-size: %spt; }", size);
    gtk_css_provider_load_from_data(e->font, css, -1, NULL);
}

/* ---------------------------------------------------------------- dictation */

static void dictation_clear(Editor *e, GtkTextBuffer *b) {
    if (!e->dict_start) return;
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_mark(b, &a, e->dict_start);
    gtk_text_buffer_get_iter_at_mark(b, &z, e->dict_end);
    e->quiet = TRUE;
    gtk_text_buffer_delete(b, &a, &z);
    e->quiet = FALSE;
}

/* Spoken words arrive in lower case and without spaces around them: fit them into the sentence. */
static char *fit_words(GtkTextBuffer *b, GtkTextIter *at, const char *words) {
    GtkTextIter prev = *at;
    gunichar before = 0, last = 0;
    if (!gtk_text_iter_starts_line(&prev) && gtk_text_iter_backward_char(&prev)) before = gtk_text_iter_get_char(&prev);
    /* the last non-space character, to know whether a sentence starts */
    GtkTextIter scan = *at;
    while (gtk_text_iter_backward_char(&scan)) {
        gunichar c = gtk_text_iter_get_char(&scan);
        if (c == '\n') break;
        if (!g_unichar_isspace(c)) {
            last = c;
            break;
        }
    }
    (void)b;
    gboolean sentence = last == 0 || last == '.' || last == '!' || last == '?' || last == ':';
    GString *out = g_string_new(NULL);
    if (before && !g_unichar_isspace(before)) g_string_append_c(out, ' ');
    if (sentence && *words) {
        gunichar first = g_utf8_get_char(words);
        char buf[8];
        buf[g_unichar_to_utf8(g_unichar_toupper(first), buf)] = 0;
        g_string_append(out, buf);
        g_string_append(out, g_utf8_next_char(words));
    } else
        g_string_append(out, words);
    return g_string_free(out, FALSE);
}

void editor_dictation_partial(GtkWidget *view, const char *text) {
    Editor *e = ed(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter at;
    if (!e->dict_start) {
        gtk_text_buffer_delete_selection(b, TRUE, TRUE);
        gtk_text_buffer_get_iter_at_mark(b, &at, gtk_text_buffer_get_insert(b));
        e->dict_start = gtk_text_buffer_create_mark(b, NULL, &at, TRUE);
        e->dict_end = gtk_text_buffer_create_mark(b, NULL, &at, FALSE);
    }
    dictation_clear(e, b);
    gtk_text_buffer_get_iter_at_mark(b, &at, e->dict_start);
    g_autofree char *fitted = fit_words(b, &at, text ? text : "");
    e->quiet = TRUE;
    gtk_text_buffer_insert_with_tags_by_name(b, &at, fitted, -1, "dictation", NULL);
    e->quiet = FALSE;
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view), e->dict_end);
}

void editor_dictation_final(GtkWidget *view, const char *text) {
    Editor *e = ed(view);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter at;
    if (e->dict_start) {
        dictation_clear(e, b);
        gtk_text_buffer_get_iter_at_mark(b, &at, e->dict_start);
        /* The marks go before the final words arrive, or the words would count as not yet dictated. */
        GtkTextMark *place = gtk_text_buffer_create_mark(b, NULL, &at, TRUE);
        gtk_text_buffer_delete_mark(b, e->dict_start);
        gtk_text_buffer_delete_mark(b, e->dict_end);
        e->dict_start = e->dict_end = NULL;
        gtk_text_buffer_get_iter_at_mark(b, &at, place);
        gtk_text_buffer_delete_mark(b, place);
    } else {
        gtk_text_buffer_delete_selection(b, TRUE, TRUE);
        gtk_text_buffer_get_iter_at_mark(b, &at, gtk_text_buffer_get_insert(b));
    }
    if (text && *text) {
        g_autofree char *fitted = fit_words(b, &at, text);
        editor_begin_action(view);
        gtk_text_buffer_insert(b, &at, fitted, -1);
        editor_end_action(view);
        gtk_text_buffer_place_cursor(b, &at);
    }
}

void editor_dictation_end(GtkWidget *view) {
    Editor *e = ed(view);
    if (!e->dict_start) return;
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    dictation_clear(e, b);
    gtk_text_buffer_delete_mark(b, e->dict_start);
    gtk_text_buffer_delete_mark(b, e->dict_end);
    e->dict_start = e->dict_end = NULL;
}

void editor_cursor_to_end(GtkWidget *view) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    gtk_text_buffer_place_cursor(b, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view), gtk_text_buffer_get_insert(b));
}

/* ---------------------------------------------------------------- phrases waiting for Whisper */

gpointer editor_dictation_pending(GtkWidget *view, const char *text) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter at;
    Editor *e = ed(view);
    if (e->dict_start) {
        dictation_clear(e, b);
        gtk_text_buffer_get_iter_at_mark(b, &at, e->dict_start);
        GtkTextMark *place = gtk_text_buffer_create_mark(b, NULL, &at, TRUE);
        gtk_text_buffer_delete_mark(b, e->dict_start);
        gtk_text_buffer_delete_mark(b, e->dict_end);
        e->dict_start = e->dict_end = NULL;
        gtk_text_buffer_get_iter_at_mark(b, &at, place);
        gtk_text_buffer_delete_mark(b, place);
    } else {
        gtk_text_buffer_delete_selection(b, TRUE, TRUE);
        gtk_text_buffer_get_iter_at_mark(b, &at, gtk_text_buffer_get_insert(b));
    }
    if (!text || !*text) return NULL;
    g_autofree char *fitted = fit_words(b, &at, text);
    Pending *p = g_new0(Pending, 1);
    int from = gtk_text_iter_get_offset(&at);
    editor_begin_action(view);
    gtk_text_buffer_insert(b, &at, fitted, -1);
    editor_end_action(view);
    /* Text put in right before the phrase (the one before it settling) or right after it (the next phrase)
     * stays outside it. */
    GtkTextIter first;
    gtk_text_buffer_get_iter_at_offset(b, &first, from);
    p->start = gtk_text_buffer_create_mark(b, NULL, &first, FALSE);
    p->end = gtk_text_buffer_create_mark(b, NULL, &at, TRUE);
    p->text = g_strdup(fitted);
    e->pending = g_list_prepend(e->pending, p);
    GtkTextIter a;
    gtk_text_buffer_get_iter_at_mark(b, &a, p->start);
    gtk_text_buffer_apply_tag_by_name(b, "dictation", &a, &at);
    gtk_text_buffer_place_cursor(b, &at);
    return p;
}

/* Puts Whisper's version in place of Vosk's words, unless they were edited meanwhile. */
void editor_dictation_settle(GtkWidget *view, gpointer handle, const char *better) {
    Pending *p = handle;
    if (!p) return;
    Editor *e = ed(view);
    e->pending = g_list_remove(e->pending, p);
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_mark(b, &a, p->start);
    gtk_text_buffer_get_iter_at_mark(b, &z, p->end);
    g_autofree char *now = gtk_text_buffer_get_text(b, &a, &z, TRUE);
    gtk_text_buffer_remove_tag_by_name(b, "dictation", &a, &z);
    if (better && *better && g_strcmp0(now, p->text) == 0) {
        GString *with = g_string_new(NULL);
        if (g_ascii_isspace(p->text[0])) g_string_append_c(with, ' ');
        g_string_append(with, better);
        /* Whisper ends a phrase with a full stop; Vosk's next phrase then starts a sentence, as Whisper's does */
        GtkTextIter cur;
        gtk_text_buffer_get_iter_at_mark(b, &cur, gtk_text_buffer_get_insert(b));
        int cursor = gtk_text_iter_get_offset(&cur), end = gtk_text_iter_get_offset(&z), start = gtk_text_iter_get_offset(&a);
        editor_begin_action(view);
        gtk_text_buffer_delete(b, &a, &z);
        gtk_text_buffer_insert(b, &a, with->str, -1);
        editor_end_action(view);
        if (cursor == end) gtk_text_buffer_place_cursor(b, &a);
        else if (cursor > end) {
            gtk_text_buffer_get_iter_at_offset(b, &cur, cursor + (int)g_utf8_strlen(with->str, -1) - (end - start));
            gtk_text_buffer_place_cursor(b, &cur);
        }
        g_string_free(with, TRUE);
    }
    gtk_text_buffer_delete_mark(b, p->start);
    gtk_text_buffer_delete_mark(b, p->end);
    g_free(p->text);
    g_free(p);
}

char *editor_text_before_cursor(GtkWidget *view, int max_chars) {
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    GtkTextIter a, z;
    gtk_text_buffer_get_iter_at_mark(b, &z, gtk_text_buffer_get_insert(b));
    a = z;
    gtk_text_iter_backward_chars(&a, max_chars);
    return gtk_text_buffer_get_text(b, &a, &z, FALSE);
}
