/* Markup: arrows, boxes, a pen, a highlighter, text and pixelation on a screenshot, with undo. */
#include "shot.h"
#include <math.h>
#include <string.h>

typedef enum { TOOL_ARROW, TOOL_RECT, TOOL_PEN, TOOL_HIGHLIGHT, TOOL_TEXT, TOOL_BLUR, TOOL_COUNT } Tool;

typedef struct {
    Tool tool;
    GdkRGBA color;
    double width;  /* stroke width in image pixels */
    double x0, y0, x1, y1;
    GArray *points;  /* pen: double pairs */
    char *text;
} Mark;

typedef struct {
    GApplication *app;
    char *path;
    GtkWidget *window, *area, *overlay, *entry, *undo, *redo, *done, *color_icon;
    GtkWidget *tool_buttons[TOOL_COUNT], *width_buttons[3];
    cairo_surface_t *base;
    int pw, ph;
    double unit;  /* stroke unit, larger for big (HiDPI) pictures */
    GPtrArray *marks, *undone;
    Mark *live;
    Tool tool;
    GdkRGBA color;
    int width_step;  /* 0 thin, 1 medium, 2 thick */
    double scale, ox, oy;  /* picture to widget */
    double entry_x, entry_y;
    guint commit_idle;
    bool changed;
} Editor;

static const char *const swatches[] = {"#ff3b30", "#ff9500", "#ffcc00", "#34c759", "#0a84ff", "#af52de", "#1c1c1e", "#ffffff"};
static const double widths[] = {3, 5, 9};

static void mark_free(gpointer data) {
    Mark *m = data;
    if (m->points) g_array_unref(m->points);
    g_free(m->text);
    g_free(m);
}

/* ---- Rendering, shared by the view and the saved file ---- */

static void draw_arrow(cairo_t *cr, Mark *m) {
    double dx = m->x1 - m->x0, dy = m->y1 - m->y0, len = hypot(dx, dy);
    if (len < 1) return;
    double head = MAX(m->width * 4.2, 14), spread = 0.45;
    head = MIN(head, len * 0.9);
    double a = atan2(dy, dx);
    double bx = m->x1 - cos(a) * head * 0.8, by = m->y1 - sin(a) * head * 0.8;
    gdk_cairo_set_source_rgba(cr, &m->color);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, m->width);
    cairo_move_to(cr, m->x0, m->y0);
    cairo_line_to(cr, bx, by);
    cairo_stroke(cr);
    cairo_move_to(cr, m->x1, m->y1);
    cairo_line_to(cr, m->x1 - head * cos(a - spread), m->y1 - head * sin(a - spread));
    cairo_line_to(cr, m->x1 - head * cos(a + spread), m->y1 - head * sin(a + spread));
    cairo_close_path(cr);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, m->width * 0.6);
    cairo_fill_preserve(cr);
    cairo_stroke(cr);
}

static void mark_box(Mark *m, double *x, double *y, double *w, double *h) {
    *x = MIN(m->x0, m->x1);
    *y = MIN(m->y0, m->y1);
    *w = fabs(m->x1 - m->x0);
    *h = fabs(m->y1 - m->y0);
}

static void pixelate(cairo_t *cr, cairo_surface_t *base, Mark *m, double unit) {
    double x, y, w, h;
    mark_box(m, &x, &y, &w, &h);
    if (w < 2 || h < 2) return;
    double block = MAX(6, 11 * unit);
    int sw = MAX(1, (int)ceil(w / block)), sh = MAX(1, (int)ceil(h / block));
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
    cairo_t *s = cairo_create(small);
    cairo_scale(s, sw / w, sh / h);
    cairo_set_source_surface(s, base, -x, -y);
    cairo_pattern_set_filter(cairo_get_source(s), CAIRO_FILTER_GOOD);
    cairo_paint(s);
    cairo_destroy(s);
    cairo_save(cr);
    cairo_rectangle(cr, x, y, w, h);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, w / sw, h / sh);
    cairo_set_source_surface(cr, small, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(small);
}

static PangoLayout *text_layout(cairo_t *cr, Mark *m) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Inter, Sans Bold");
    pango_font_description_set_absolute_size(font, m->width * 4 * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, m->text ? m->text : "", -1);
    return layout;
}

static bool dark(const GdkRGBA *c) {
    return 0.299 * c->red + 0.587 * c->green + 0.114 * c->blue < 0.55;
}

static void draw_mark(cairo_t *cr, Editor *e, Mark *m) {
    cairo_save(cr);
    double x, y, w, h;
    switch (m->tool) {
    case TOOL_ARROW: draw_arrow(cr, m); break;
    case TOOL_RECT:
        mark_box(m, &x, &y, &w, &h);
        shot_rounded_rect(cr, x, y, w, h, m->width);
        gdk_cairo_set_source_rgba(cr, &m->color);
        cairo_set_line_width(cr, m->width);
        cairo_stroke(cr);
        break;
    case TOOL_HIGHLIGHT:
        mark_box(m, &x, &y, &w, &h);
        cairo_rectangle(cr, x, y, w, h);
        cairo_set_source_rgba(cr, 1.0, 0.84, 0.04, 0.42);  /* a highlighter is yellow, whatever the pen color */
        cairo_fill(cr);
        break;
    case TOOL_PEN:
        if (m->points && m->points->len >= 2) {
            double *p = (double *)m->points->data;
            cairo_move_to(cr, p[0], p[1]);
            for (guint i = 2; i + 1 < m->points->len; i += 2) cairo_line_to(cr, p[i], p[i + 1]);
            if (m->points->len == 2) cairo_line_to(cr, p[0] + 0.01, p[1]);
            gdk_cairo_set_source_rgba(cr, &m->color);
            cairo_set_line_width(cr, m->width);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
            cairo_stroke(cr);
        }
        break;
    case TOOL_TEXT: {
        PangoLayout *layout = text_layout(cr, m);
        cairo_move_to(cr, m->x0, m->y0);
        pango_cairo_layout_path(cr, layout);
        if (dark(&m->color)) cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
        else cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
        cairo_set_line_width(cr, MAX(2, m->width * 0.7));
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_stroke(cr);
        cairo_move_to(cr, m->x0, m->y0);
        gdk_cairo_set_source_rgba(cr, &m->color);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
        break;
    }
    case TOOL_BLUR: pixelate(cr, e->base, m, e->unit); break;
    default: break;
    }
    cairo_restore(cr);
}

static void render(cairo_t *cr, Editor *e) {
    cairo_set_source_surface(cr, e->base, 0, 0);
    cairo_paint(cr);
    for (guint i = 0; i < e->marks->len; ++i) draw_mark(cr, e, e->marks->pdata[i]);
    if (e->live) draw_mark(cr, e, e->live);
}

static cairo_surface_t *render_image(Editor *e) {
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, e->pw, e->ph);
    cairo_t *cr = cairo_create(out);
    Mark *live = e->live;
    e->live = NULL;
    render(cr, e);
    e->live = live;
    cairo_destroy(cr);
    return out;
}

/* ---- View ---- */

static void layout_view(Editor *e) {
    int aw = gtk_widget_get_allocated_width(e->area), ah = gtk_widget_get_allocated_height(e->area);
    double pad = 28;
    e->scale = MIN(1.0, MIN((aw - 2 * pad) / e->pw, (ah - 2 * pad) / e->ph));
    if (e->scale <= 0) e->scale = 0.01;
    e->ox = (aw - e->pw * e->scale) / 2;
    e->oy = (ah - e->ph * e->scale) / 2;
}

static gboolean draw_view(GtkWidget *w, cairo_t *cr, Editor *e) {
    GtkStyleContext *style = gtk_widget_get_style_context(w);
    gtk_render_background(style, cr, 0, 0, gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w));
    layout_view(e);
    double iw = e->pw * e->scale, ih = e->ph * e->scale;
    for (int i = 5; i >= 1; --i) {
        cairo_rectangle(cr, e->ox - i, e->oy - i + 2, iw + 2 * i, ih + 2 * i);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.04);
        cairo_fill(cr);
    }
    cairo_save(cr);
    cairo_rectangle(cr, e->ox, e->oy, iw, ih);
    cairo_clip(cr);
    cairo_translate(cr, e->ox, e->oy);
    cairo_scale(cr, e->scale, e->scale);
    render(cr, e);
    cairo_restore(cr);
    return TRUE;
}

static void to_image(Editor *e, double wx, double wy, double *x, double *y) {
    *x = CLAMP((wx - e->ox) / e->scale, 0, e->pw);
    *y = CLAMP((wy - e->oy) / e->scale, 0, e->ph);
}

static void sync_buttons(Editor *e) {
    gtk_widget_set_sensitive(e->undo, e->marks->len > 0);
    gtk_widget_set_sensitive(e->redo, e->undone->len > 0);
}

static void push(Editor *e, Mark *m) {
    g_ptr_array_add(e->marks, m);
    g_ptr_array_set_size(e->undone, 0);
    e->changed = true;
    sync_buttons(e);
    gtk_widget_queue_draw(e->area);
}

/* ---- Text ---- */

static void commit_text(Editor *e) {
    if (!e->entry) return;
    GtkWidget *entry = e->entry;
    e->entry = NULL;
    const char *text = gtk_entry_get_text(GTK_ENTRY(entry));
    if (text && *text) {
        Mark *m = g_new0(Mark, 1);
        m->tool = TOOL_TEXT;
        m->color = e->color;
        m->width = widths[e->width_step] * e->unit;
        m->x0 = e->entry_x;
        m->y0 = e->entry_y;
        m->text = g_strdup(text);
        push(e, m);
    }
    gtk_widget_destroy(entry);
    gtk_widget_grab_focus(e->area);
}

static void entry_activate(GtkEntry *entry, Editor *e) {
    (void)entry;
    commit_text(e);
}

static gboolean commit_later(gpointer data) {
    Editor *e = data;
    e->commit_idle = 0;
    commit_text(e);
    return G_SOURCE_REMOVE;
}

static gboolean entry_focus_out(GtkWidget *w, GdkEvent *ev, Editor *e) {
    (void)w; (void)ev;
    if (!e->commit_idle) e->commit_idle = g_idle_add(commit_later, e);
    return FALSE;
}

static gboolean entry_key(GtkWidget *w, GdkEventKey *ev, Editor *e) {
    if (ev->keyval != GDK_KEY_Escape) return FALSE;
    gtk_entry_set_text(GTK_ENTRY(w), "");
    commit_text(e);
    return TRUE;
}

static void start_text(Editor *e, double x, double y) {
    commit_text(e);
    e->entry_x = x;
    e->entry_y = y;
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_has_frame(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(entry), "fg-shot-text-entry");
    PangoAttrList *attrs = pango_attr_list_new();
    PangoFontDescription *font = pango_font_description_from_string("Inter, Sans Bold");
    pango_font_description_set_absolute_size(font, MAX(9, widths[e->width_step] * e->unit * 4 * e->scale) * PANGO_SCALE);
    pango_attr_list_insert(attrs, pango_attr_font_desc_new(font));
    pango_font_description_free(font);
    GdkRGBA c = e->color;
    if (c.red > 0.9 && c.green > 0.9 && c.blue > 0.9) c = (GdkRGBA){0.3, 0.3, 0.3, 1};
    pango_attr_list_insert(attrs, pango_attr_foreground_new((guint16)(c.red * 65535), (guint16)(c.green * 65535),
                                                            (guint16)(c.blue * 65535)));
    gtk_entry_set_attributes(GTK_ENTRY(entry), attrs);
    pango_attr_list_unref(attrs);
    gtk_widget_set_halign(entry, GTK_ALIGN_START);
    gtk_widget_set_valign(entry, GTK_ALIGN_START);
    gtk_widget_set_margin_start(entry, MAX(0, (int)(e->ox + x * e->scale) - 4));
    gtk_widget_set_margin_top(entry, MAX(0, (int)(e->oy + y * e->scale) - 1));
    g_signal_connect(entry, "activate", G_CALLBACK(entry_activate), e);
    g_signal_connect(entry, "focus-out-event", G_CALLBACK(entry_focus_out), e);
    g_signal_connect(entry, "key-press-event", G_CALLBACK(entry_key), e);
    gtk_overlay_add_overlay(GTK_OVERLAY(e->overlay), entry);
    gtk_widget_show(entry);
    gtk_widget_grab_focus(entry);
    e->entry = entry;
}

/* ---- Pointer ---- */

static gboolean press(GtkWidget *w, GdkEventButton *ev, Editor *e) {
    (void)w;
    if (ev->button != 1 || ev->type != GDK_BUTTON_PRESS) return FALSE;
    double x, y;
    to_image(e, ev->x, ev->y, &x, &y);
    if (e->tool == TOOL_TEXT) {
        if (e->entry) commit_text(e);
        else start_text(e, x, y);
        return TRUE;
    }
    commit_text(e);
    gtk_widget_grab_focus(e->area);
    Mark *m = g_new0(Mark, 1);
    m->tool = e->tool;
    m->color = e->color;
    m->width = widths[e->width_step] * e->unit;
    if (m->tool == TOOL_HIGHLIGHT) m->width *= 2;
    m->x0 = m->x1 = x;
    m->y0 = m->y1 = y;
    if (m->tool == TOOL_PEN) {
        m->points = g_array_new(FALSE, FALSE, sizeof(double));
        g_array_append_val(m->points, x);
        g_array_append_val(m->points, y);
    }
    e->live = m;
    gtk_widget_queue_draw(e->area);
    return TRUE;
}

static gboolean motion(GtkWidget *w, GdkEventMotion *ev, Editor *e) {
    (void)w;
    if (!e->live) return FALSE;
    double x, y;
    to_image(e, ev->x, ev->y, &x, &y);
    if (e->live->tool == TOOL_PEN) {
        g_array_append_val(e->live->points, x);
        g_array_append_val(e->live->points, y);
    } else if ((ev->state & GDK_SHIFT_MASK) && e->live->tool == TOOL_ARROW) {
        /* Shift keeps arrows at multiples of 45 degrees. */
        double a = round(atan2(y - e->live->y0, x - e->live->x0) / (G_PI / 4)) * (G_PI / 4);
        double len = hypot(x - e->live->x0, y - e->live->y0);
        x = e->live->x0 + cos(a) * len;
        y = e->live->y0 + sin(a) * len;
    } else if (ev->state & GDK_SHIFT_MASK) {
        double side = MAX(fabs(x - e->live->x0), fabs(y - e->live->y0));
        x = e->live->x0 + copysign(side, x - e->live->x0);
        y = e->live->y0 + copysign(side, y - e->live->y0);
    }
    e->live->x1 = x;
    e->live->y1 = y;
    gtk_widget_queue_draw(e->area);
    return TRUE;
}

static gboolean release(GtkWidget *w, GdkEventButton *ev, Editor *e) {
    (void)w;
    if (ev->button != 1 || !e->live) return FALSE;
    Mark *m = e->live;
    e->live = NULL;
    bool tiny = m->tool != TOOL_PEN && hypot(m->x1 - m->x0, m->y1 - m->y0) < 3;
    if (tiny) mark_free(m);
    else push(e, m);
    gtk_widget_queue_draw(e->area);
    return TRUE;
}

/* ---- Commands ---- */

static void undo(Editor *e) {
    commit_text(e);
    if (!e->marks->len) return;
    g_ptr_array_add(e->undone, g_ptr_array_steal_index(e->marks, e->marks->len - 1));
    e->changed = true;
    sync_buttons(e);
    gtk_widget_queue_draw(e->area);
}

static void redo(Editor *e) {
    if (!e->undone->len) return;
    g_ptr_array_add(e->marks, g_ptr_array_steal_index(e->undone, e->undone->len - 1));
    sync_buttons(e);
    gtk_widget_queue_draw(e->area);
}

static bool write_to(Editor *e, const char *path) {
    commit_text(e);
    cairo_surface_t *img = render_image(e);
    cairo_status_t status = cairo_surface_write_to_png(img, path);
    cairo_surface_destroy(img);
    if (status != CAIRO_STATUS_SUCCESS) {
        GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(e->window), GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                              "Could not save the picture");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", cairo_status_to_string(status));
        gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
        return false;
    }
    return true;
}

static void copy(Editor *e) {
    g_autofree char *temp = g_build_filename(g_get_user_runtime_dir(), "stillo-markup.png", NULL);
    if (write_to(e, temp)) shot_copy_image(e->app, NULL, temp);
}

static void finish_editing(Editor *e) {
    commit_text(e);
    if (e->changed && !write_to(e, e->path)) return;
    if (e->changed && shot_setting_bool("copy-to-clipboard", true)) shot_copy_image(e->app, NULL, e->path);
    e->changed = false;
    gtk_widget_destroy(e->window);
}

static void save_as(Editor *e) {
    GtkFileChooserNative *chooser = gtk_file_chooser_native_new("Save Screenshot As", GTK_WINDOW(e->window),
                                                                GTK_FILE_CHOOSER_ACTION_SAVE, "_Save", "_Cancel");
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(chooser), TRUE);
    g_autofree char *dir = g_path_get_dirname(e->path);
    g_autofree char *name = g_path_get_basename(e->path);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser), dir);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(chooser), name);
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        if (path && write_to(e, path)) e->changed = false;
    }
    g_object_unref(chooser);
}

static void trash(Editor *e) {
    g_autoptr(GFile) f = g_file_new_for_path(e->path);
    g_file_trash(f, NULL, NULL);
    e->changed = false;
    gtk_widget_destroy(e->window);
}

static gboolean delete_event(GtkWidget *w, GdkEvent *ev, Editor *e) {
    (void)w; (void)ev;
    commit_text(e);
    if (!e->changed) return FALSE;
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(e->window), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                          "Keep your markup?");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "The screenshot has changes that are not saved yet.");
    gtk_dialog_add_buttons(GTK_DIALOG(d), "_Discard", GTK_RESPONSE_REJECT, "_Cancel", GTK_RESPONSE_CANCEL, "_Save",
                           GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
    int r = gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
    if (r == GTK_RESPONSE_ACCEPT) {
        finish_editing(e);
        return TRUE;
    }
    return r != GTK_RESPONSE_REJECT;
}

static void destroyed(GtkWidget *w, Editor *e) {
    (void)w;
    if (e->commit_idle) g_source_remove(e->commit_idle);
    g_ptr_array_unref(e->marks);
    g_ptr_array_unref(e->undone);
    if (e->live) mark_free(e->live);
    cairo_surface_destroy(e->base);
    g_free(e->path);
    g_application_release(e->app);
    g_free(e);
}

/* ---- Toolbar ---- */

static gboolean draw_tool_icon(GtkWidget *w, cairo_t *cr, gpointer data) {
    Tool tool = (Tool)GPOINTER_TO_INT(data);
    GdkRGBA fg;
    gtk_style_context_get_color(gtk_widget_get_style_context(w), gtk_widget_get_state_flags(w), &fg);
    gdk_cairo_set_source_rgba(cr, &fg);
    double cx = gtk_widget_get_allocated_width(w) / 2., cy = gtk_widget_get_allocated_height(w) / 2.;
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    switch (tool) {
    case TOOL_ARROW: {
        Mark m = {.tool = TOOL_ARROW, .color = fg, .width = 1.7, .x0 = cx - 6, .y0 = cy + 6, .x1 = cx + 6, .y1 = cy - 6};
        draw_arrow(cr, &m);
        break;
    }
    case TOOL_RECT: shot_rounded_rect(cr, cx - 7.5, cy - 5.5, 15, 11, 2); cairo_stroke(cr); break;
    case TOOL_PEN:
        cairo_move_to(cr, cx - 7, cy + 4);
        cairo_curve_to(cr, cx - 4, cy - 6, cx - 1, cy - 6, cx, cy);
        cairo_curve_to(cr, cx + 1, cy + 6, cx + 4, cy + 6, cx + 7, cy - 4);
        cairo_stroke(cr);
        break;
    case TOOL_HIGHLIGHT:
        cairo_set_source_rgba(cr, 1.0, 0.84, 0.04, 0.9);
        cairo_rectangle(cr, cx - 8, cy - 3, 16, 7);
        cairo_fill(cr);
        gdk_cairo_set_source_rgba(cr, &fg);
        cairo_move_to(cr, cx - 8, cy + 6.5);
        cairo_line_to(cr, cx + 8, cy + 6.5);
        cairo_stroke(cr);
        break;
    case TOOL_TEXT: {
        PangoLayout *l = gtk_widget_create_pango_layout(w, NULL);
        pango_layout_set_markup(l, "<span weight='bold' size='13000' font_family='serif'>T</span>", -1);
        int tw, th;
        pango_layout_get_pixel_size(l, &tw, &th);
        cairo_move_to(cr, cx - tw / 2., cy - th / 2.);
        pango_cairo_show_layout(cr, l);
        g_object_unref(l);
        break;
    }
    case TOOL_BLUR:
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) {
                cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, ((i + j) % 2) ? 0.9 : 0.35);
                cairo_rectangle(cr, cx - 8 + i * 4, cy - 8 + j * 4, 4, 4);
                cairo_fill(cr);
            }
        break;
    default: break;
    }
    return TRUE;
}

typedef struct {
    Editor *e;
    int value;
} Choice;

static void tool_toggled(GtkToggleButton *b, Choice *c) {
    if (!gtk_toggle_button_get_active(b)) return;
    commit_text(c->e);
    c->e->tool = (Tool)c->value;
    GdkWindow *win = gtk_widget_get_window(c->e->area);
    if (win) {
        GdkCursor *cursor = gdk_cursor_new_from_name(gdk_window_get_display(win), c->value == TOOL_TEXT ? "text" : "crosshair");
        gdk_window_set_cursor(win, cursor);
        if (cursor) g_object_unref(cursor);
    }
}

static gboolean draw_color(GtkWidget *w, cairo_t *cr, Editor *e) {
    double cx = gtk_widget_get_allocated_width(w) / 2., cy = gtk_widget_get_allocated_height(w) / 2.;
    cairo_arc(cr, cx, cy, 8, 0, 2 * G_PI);
    gdk_cairo_set_source_rgba(cr, &e->color);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.6);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return TRUE;
}

static gboolean draw_swatch(GtkWidget *w, cairo_t *cr, gpointer data) {
    GdkRGBA c;
    gdk_rgba_parse(&c, data);
    double cx = gtk_widget_get_allocated_width(w) / 2., cy = gtk_widget_get_allocated_height(w) / 2.;
    cairo_arc(cr, cx, cy, 9, 0, 2 * G_PI);
    gdk_cairo_set_source_rgba(cr, &c);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.5);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return TRUE;
}

static gboolean draw_width(GtkWidget *w, cairo_t *cr, gpointer data) {
    GdkRGBA fg;
    gtk_style_context_get_color(gtk_widget_get_style_context(w), gtk_widget_get_state_flags(w), &fg);
    gdk_cairo_set_source_rgba(cr, &fg);
    double cy = gtk_widget_get_allocated_height(w) / 2.;
    cairo_set_line_width(cr, widths[GPOINTER_TO_INT(data)] * 0.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, 6, cy);
    cairo_line_to(cr, gtk_widget_get_allocated_width(w) - 6, cy);
    cairo_stroke(cr);
    return TRUE;
}

static void swatch_clicked(GtkButton *b, Choice *c) {
    gdk_rgba_parse(&c->e->color, swatches[c->value]);
    shot_setting_set_int("markup-color", c->value);
    gtk_widget_queue_draw(c->e->color_icon);
    GtkWidget *pop = gtk_widget_get_ancestor(GTK_WIDGET(b), GTK_TYPE_POPOVER);
    if (pop) gtk_popover_popdown(GTK_POPOVER(pop));
}

static void width_toggled(GtkToggleButton *b, Choice *c) {
    if (!gtk_toggle_button_get_active(b)) return;
    c->e->width_step = c->value;
    shot_setting_set_int("markup-width", c->value);
}

static Choice *choice(Editor *e, int value) {
    Choice *c = g_new(Choice, 1);
    c->e = e;
    c->value = value;
    g_object_set_data_full(G_OBJECT(e->window), g_strdup_printf("choice-%p", (void *)c), c, g_free);
    return c;
}

static GtkWidget *style_popover(Editor *e, GtkWidget *relative) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    for (int i = 0; i < (int)G_N_ELEMENTS(swatches); ++i) {
        GtkWidget *b = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
        GtkWidget *dot = gtk_drawing_area_new();
        gtk_widget_set_size_request(dot, 22, 22);
        g_signal_connect(dot, "draw", G_CALLBACK(draw_swatch), (gpointer)swatches[i]);
        gtk_container_add(GTK_CONTAINER(b), dot);
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "fg-shot-swatch");
        g_signal_connect(b, "clicked", G_CALLBACK(swatch_clicked), choice(e, i));
        gtk_grid_attach(GTK_GRID(grid), b, i % 4, i / 4, 1, 1);
    }
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "linked");
    GSList *group = NULL;
    static const char *const names[] = {"Thin", "Medium", "Thick"};
    for (int i = 0; i < 3; ++i) {
        GtkWidget *b = gtk_radio_button_new(group);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        GtkWidget *line = gtk_drawing_area_new();
        gtk_widget_set_size_request(line, 40, 18);
        g_signal_connect(line, "draw", G_CALLBACK(draw_width), GINT_TO_POINTER(i));
        gtk_container_add(GTK_CONTAINER(b), line);
        gtk_widget_set_tooltip_text(b, names[i]);
        if (i == e->width_step) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), TRUE);
        g_signal_connect(b, "toggled", G_CALLBACK(width_toggled), choice(e, i));
        gtk_box_pack_start(GTK_BOX(row), b, TRUE, TRUE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    gtk_widget_show_all(box);
    GtkWidget *pop = gtk_popover_new(relative);
    gtk_container_add(GTK_CONTAINER(pop), box);
    return pop;
}

static void undo_clicked(GtkButton *b, Editor *e) { (void)b; undo(e); }
static void redo_clicked(GtkButton *b, Editor *e) { (void)b; redo(e); }
static void copy_clicked(GtkButton *b, Editor *e) { (void)b; copy(e); }
static void done_clicked(GtkButton *b, Editor *e) { (void)b; finish_editing(e); }
static void save_as_clicked(GtkButton *b, Editor *e) { (void)b; save_as(e); }
static void trash_clicked(GtkButton *b, Editor *e) { (void)b; trash(e); }

static GtkWidget *icon_button(const char *icon, const char *tip, GCallback cb, Editor *e) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    g_signal_connect(b, "clicked", cb, e);
    return b;
}

static gboolean window_key(GtkWidget *w, GdkEventKey *ev, Editor *e) {
    (void)w;
    if (e->entry && gtk_widget_has_focus(e->entry)) return FALSE;
    GdkModifierType mods = ev->state & gtk_accelerator_get_default_mod_mask();
    guint key = gdk_keyval_to_lower(ev->keyval);
    if (mods == GDK_CONTROL_MASK && key == GDK_KEY_z) undo(e);
    else if ((mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && key == GDK_KEY_z) || (mods == GDK_CONTROL_MASK && key == GDK_KEY_y)) redo(e);
    else if (mods == GDK_CONTROL_MASK && key == GDK_KEY_c) copy(e);
    else if (mods == GDK_CONTROL_MASK && key == GDK_KEY_s) finish_editing(e);
    else if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && key == GDK_KEY_s) save_as(e);
    else if (mods == 0 && key == GDK_KEY_Escape) gtk_window_close(GTK_WINDOW(e->window));
    else if (mods == 0) {
        static const guint keys[TOOL_COUNT] = {GDK_KEY_a, GDK_KEY_r, GDK_KEY_p, GDK_KEY_h, GDK_KEY_t, GDK_KEY_b};
        for (int t = 0; t < TOOL_COUNT; ++t)
            if (key == keys[t]) {
                gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->tool_buttons[t]), TRUE);
                return TRUE;
            }
        return FALSE;
    } else return FALSE;
    return TRUE;
}

void shot_editor_open(GApplication *app, const char *path) {
    GError *error = NULL;
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path, &error);
    if (!pixbuf) {
        shot_notify("Could not open the screenshot", error ? error->message : path);
        g_clear_error(&error);
        return;
    }
    Editor *e = g_new0(Editor, 1);
    e->app = app;
    e->path = g_strdup(path);
    e->pw = gdk_pixbuf_get_width(pixbuf);
    e->ph = gdk_pixbuf_get_height(pixbuf);
    e->base = cairo_image_surface_create(CAIRO_FORMAT_RGB24, e->pw, e->ph);
    cairo_t *cr = cairo_create(e->base);
    gdk_cairo_set_source_pixbuf(cr, pixbuf, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    g_object_unref(pixbuf);
    e->unit = MAX(1.0, MAX(e->pw, e->ph) / 1800.0);
    e->marks = g_ptr_array_new_with_free_func(mark_free);
    e->undone = g_ptr_array_new_with_free_func(mark_free);
    int color = CLAMP(shot_setting_int("markup-color", 0), 0, (int)G_N_ELEMENTS(swatches) - 1);
    gdk_rgba_parse(&e->color, swatches[color]);
    e->width_step = CLAMP(shot_setting_int("markup-width", 1), 0, 2);
    g_application_hold(app);

    e->window = gtk_application_window_new(GTK_APPLICATION(app));
    gtk_style_context_add_class(gtk_widget_get_style_context(e->window), "fg-shot-editor");
    gtk_window_set_icon_name(GTK_WINDOW(e->window), "org.stillo.Screenshot");
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "Markup");
    g_autofree char *name = g_path_get_basename(path);
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header), name);
    gtk_window_set_titlebar(GTK_WINDOW(e->window), header);

    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(tools), "linked");
    static const char *const tips[TOOL_COUNT] = {"Arrow (A)", "Rectangle (R)", "Pen (P)", "Highlight (H)", "Text (T)",
                                                 "Pixelate (B)"};
    GSList *group = NULL;
    for (int t = 0; t < TOOL_COUNT; ++t) {
        GtkWidget *b = gtk_radio_button_new(group);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        GtkWidget *icon = gtk_drawing_area_new();
        gtk_widget_set_size_request(icon, 22, 20);
        g_signal_connect(icon, "draw", G_CALLBACK(draw_tool_icon), GINT_TO_POINTER(t));
        gtk_container_add(GTK_CONTAINER(b), icon);
        gtk_widget_set_tooltip_text(b, tips[t]);
        g_signal_connect(b, "toggled", G_CALLBACK(tool_toggled), choice(e, t));
        gtk_box_pack_start(GTK_BOX(tools), b, FALSE, FALSE, 0);
        e->tool_buttons[t] = b;
    }
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), tools);
    GtkWidget *style = gtk_menu_button_new();
    e->color_icon = gtk_drawing_area_new();
    gtk_widget_set_size_request(e->color_icon, 22, 20);
    g_signal_connect(e->color_icon, "draw", G_CALLBACK(draw_color), e);
    gtk_container_add(GTK_CONTAINER(style), e->color_icon);
    gtk_widget_set_tooltip_text(style, "Color and Line Width");
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(style), style_popover(e, style));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), style);
    GtkWidget *history = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(history), "linked");
    e->undo = icon_button("edit-undo-symbolic", "Undo (Ctrl+Z)", G_CALLBACK(undo_clicked), e);
    e->redo = icon_button("edit-redo-symbolic", "Redo (Ctrl+Shift+Z)", G_CALLBACK(redo_clicked), e);
    gtk_box_pack_start(GTK_BOX(history), e->undo, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(history), e->redo, FALSE, FALSE, 0);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), history);

    e->done = gtk_button_new_with_label("Done");
    gtk_widget_set_tooltip_text(e->done, "Save and Close (Ctrl+S)");
    gtk_style_context_add_class(gtk_widget_get_style_context(e->done), "suggested-action");
    gtk_widget_set_valign(e->done, GTK_ALIGN_CENTER);
    g_signal_connect(e->done, "clicked", G_CALLBACK(done_clicked), e);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), e->done);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), icon_button("edit-copy-symbolic", "Copy (Ctrl+C)", G_CALLBACK(copy_clicked), e));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), icon_button("document-save-as-symbolic", "Save As… (Ctrl+Shift+S)", G_CALLBACK(save_as_clicked), e));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), icon_button("user-trash-symbolic", "Move to Trash", G_CALLBACK(trash_clicked), e));

    e->overlay = gtk_overlay_new();
    e->area = gtk_drawing_area_new();
    gtk_widget_set_can_focus(e->area, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->area), "fg-shot-canvas");
    gtk_widget_add_events(e->area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK);
    g_signal_connect(e->area, "draw", G_CALLBACK(draw_view), e);
    g_signal_connect(e->area, "button-press-event", G_CALLBACK(press), e);
    g_signal_connect(e->area, "motion-notify-event", G_CALLBACK(motion), e);
    g_signal_connect(e->area, "button-release-event", G_CALLBACK(release), e);
    gtk_container_add(GTK_CONTAINER(e->overlay), e->area);
    gtk_container_add(GTK_CONTAINER(e->window), e->overlay);
    g_signal_connect(e->window, "key-press-event", G_CALLBACK(window_key), e);
    g_signal_connect(e->window, "delete-event", G_CALLBACK(delete_event), e);
    g_signal_connect(e->window, "destroy", G_CALLBACK(destroyed), e);

    GdkRectangle wa = {0, 0, 1280, 800};
    GdkMonitor *m = gdk_display_get_primary_monitor(gdk_display_get_default());
    if (!m) m = gdk_display_get_monitor(gdk_display_get_default(), 0);
    if (m) gdk_monitor_get_workarea(m, &wa);
    int scale = m ? gdk_monitor_get_scale_factor(m) : 1;
    double fit = MIN(1.0, MIN(wa.width * 0.8 / (e->pw / (double)scale + 56), wa.height * 0.8 / (e->ph / (double)scale + 110)));
    gtk_window_set_default_size(GTK_WINDOW(e->window), MAX(940, (int)((e->pw / (double)scale + 56) * fit)),
                                MAX(420, (int)((e->ph / (double)scale + 110) * fit)));
    sync_buttons(e);
    gtk_widget_show_all(e->window);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->tool_buttons[TOOL_ARROW]), TRUE);
    tool_toggled(GTK_TOGGLE_BUTTON(e->tool_buttons[TOOL_ARROW]), choice(e, TOOL_ARROW));
    gtk_widget_grab_focus(e->area);
    gtk_window_present(GTK_WINDOW(e->window));
}
