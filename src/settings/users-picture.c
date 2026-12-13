/* Settings > Users: round avatars and the picture chooser.
 *
 * The chooser offers monograms in the system colours, emoji on a colour (when a colour emoji font is
 * installed), the faces GNOME ships (when installed), a picture file and, when Stillo is built with GStreamer,
 * a photo from the camera. A file or photo is moved and scaled inside a circle. Whatever is chosen is drawn
 * here into a 512 px square PNG, so AccountsService always copies a plain file into its own folder, where the
 * login screen and the lock screen read it. */
#include "users.h"
#include <math.h>
#include <string.h>
#ifdef HAVE_GSTREAMER
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#endif

#define PICTURE_SIZE 512
#define FACES_DIR "/usr/share/pixmaps/faces"

/* Monogram and emoji backgrounds: the system colours as soft vertical gradients. */
static const struct {
    const char *name;
    double top[3], bottom[3];
} tints[] = {
    {"Graphite", {0.66, 0.67, 0.70}, {0.45, 0.46, 0.49}}, {"Blue", {0.42, 0.71, 1.00}, {0.04, 0.52, 1.00}},
    {"Indigo", {0.56, 0.55, 0.94}, {0.37, 0.36, 0.90}},   {"Purple", {0.84, 0.55, 0.96}, {0.75, 0.35, 0.95}},
    {"Pink", {1.00, 0.48, 0.59}, {1.00, 0.22, 0.37}},     {"Orange", {1.00, 0.76, 0.37}, {1.00, 0.62, 0.04}},
    {"Green", {0.44, 0.88, 0.55}, {0.19, 0.82, 0.35}},    {"Teal", {0.44, 0.83, 0.89}, {0.19, 0.69, 0.78}},
};
static const char *const emoji[] = {"🐱", "🐶", "🦊", "🐼", "🦉", "🐢", "🌵", "🌻", "🍀", "🍉",
                                    "⚽", "🎸", "🚲", "⛵", "🚀", "🎨", "☕", "🌙"};

char *fg_initials(const char *real_name) {
    GString *out = g_string_new(NULL);
    g_auto(GStrv) words = g_strsplit_set(real_name ? real_name : "", " \t", -1);
    const char *first = NULL, *last = NULL;
    for (int i = 0; words[i]; i++) {
        if (!*words[i] || !g_unichar_isalnum(g_utf8_get_char(words[i]))) continue;
        if (!first) first = words[i];
        else last = words[i];
    }
    if (first) g_string_append_unichar(out, g_unichar_toupper(g_utf8_get_char(first)));
    if (last) g_string_append_unichar(out, g_unichar_toupper(g_utf8_get_char(last)));
    return g_string_free(out, FALSE);
}

static void gradient(cairo_t *cr, double size, int tint) {
    cairo_pattern_t *fill = cairo_pattern_create_linear(0, 0, 0, size);
    cairo_pattern_add_color_stop_rgb(fill, 0, tints[tint].top[0], tints[tint].top[1], tints[tint].top[2]);
    cairo_pattern_add_color_stop_rgb(fill, 1, tints[tint].bottom[0], tints[tint].bottom[1], tints[tint].bottom[2]);
    cairo_rectangle(cr, 0, 0, size, size);
    cairo_set_source(cr, fill);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);
}

/* Text centred in a square, by its ink. */
static void centered_text(cairo_t *cr, double size, const char *text, const char *font, double fraction,
                          gboolean white) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(font);
    pango_font_description_set_absolute_size(desc, size * fraction * PANGO_SCALE);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text, -1);
    PangoRectangle ink;
    pango_layout_get_pixel_extents(layout, &ink, NULL);
    cairo_move_to(cr, (size - ink.width) / 2.0 - ink.x, (size - ink.height) / 2.0 - ink.y);
    if (white) cairo_set_source_rgb(cr, 1, 1, 1);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
}

static void draw_monogram(cairo_t *cr, double size, const char *real_name, int tint) {
    gradient(cr, size, tint);
    g_autofree char *initials = fg_initials(real_name);
    if (*initials) {
        centered_text(cr, size, initials, "Inter Semi-Bold", 0.40, TRUE);
    } else {
        /* A silhouette for someone without a name. */
        cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
        cairo_arc(cr, size / 2, size * 0.38, size * 0.17, 0, 2 * G_PI);
        cairo_fill(cr);
        cairo_arc(cr, size / 2, size * 0.98, size * 0.36, G_PI, 2 * G_PI);
        cairo_fill(cr);
    }
}

static GdkPixbuf *render(int kind, int index, const char *real_name) {
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, PICTURE_SIZE, PICTURE_SIZE);
    cairo_t *cr = cairo_create(surface);
    if (kind == 0) {
        draw_monogram(cr, PICTURE_SIZE, real_name, index);
    } else {
        gradient(cr, PICTURE_SIZE, 1 + index % (G_N_ELEMENTS(tints) - 1));
        centered_text(cr, PICTURE_SIZE, emoji[index], "Noto Color Emoji", 0.52, FALSE);
    }
    cairo_destroy(cr);
    GdkPixbuf *out = gdk_pixbuf_get_from_surface(surface, 0, 0, PICTURE_SIZE, PICTURE_SIZE);
    cairo_surface_destroy(surface);
    return out;
}

static gboolean emoji_available(void) {
    static int known = -1;
    if (known >= 0) return known;
    PangoFontMap *map = pango_cairo_font_map_get_default();
    PangoContext *context = pango_font_map_create_context(map);
    PangoLayout *layout = pango_layout_new(context);
    PangoFontDescription *desc = pango_font_description_from_string("Noto Color Emoji 20");
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, emoji[0], -1);
    known = pango_layout_get_unknown_glyphs_count(layout) == 0;
    /* A font that only draws outlines is not what people expect here. */
    PangoFont *font = pango_font_map_load_font(map, context, desc);
    if (font) {
        PangoFontDescription *real = pango_font_describe(font);
        const char *family = pango_font_description_get_family(real);
        if (!family || !strstr(family, "Emoji")) known = 0;
        pango_font_description_free(real);
        g_object_unref(font);
    }
    pango_font_description_free(desc);
    g_object_unref(layout);
    g_object_unref(context);
    return known;
}

/* ---- the round avatar widget ---- */

typedef struct {
    GdkPixbuf *picture;
    char *real_name;
    int size;
} Avatar;

static void avatar_free(gpointer data) {
    Avatar *a = data;
    g_clear_object(&a->picture);
    g_free(a->real_name);
    g_free(a);
}

/* Paints a picture so it covers a square, centred. */
static void cover(cairo_t *cr, GdkPixbuf *picture, double x, double y, double size) {
    double w = gdk_pixbuf_get_width(picture), h = gdk_pixbuf_get_height(picture);
    double scale = size / MIN(w, h);
    cairo_save(cr);
    cairo_translate(cr, x + (size - w * scale) / 2, y + (size - h * scale) / 2);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, picture, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
}

static gboolean avatar_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    Avatar *a = g_object_get_data(G_OBJECT(widget), "fg-avatar");
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    double size = MIN(w, h), x = (w - size) / 2, y = (h - size) / 2;
    cairo_save(cr);
    cairo_arc(cr, x + size / 2, y + size / 2, size / 2, 0, 2 * G_PI);
    cairo_clip(cr);
    if (a->picture) {
        cover(cr, a->picture, x, y, size);
    } else {
        cairo_translate(cr, x, y);
        draw_monogram(cr, size, a->real_name, 0);
    }
    cairo_restore(cr);
    /* A hairline inside the edge keeps light pictures apart from a light page. */
    cairo_new_path(cr);
    cairo_arc(cr, x + size / 2, y + size / 2, size / 2 - 0.5, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.10);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return FALSE;
}

GtkWidget *fg_avatar_new(int size) {
    GtkWidget *area = gtk_drawing_area_new();
    Avatar *a = g_new0(Avatar, 1);
    a->size = size;
    g_object_set_data_full(G_OBJECT(area), "fg-avatar", a, avatar_free);
    gtk_widget_set_size_request(area, size, size);
    gtk_widget_set_halign(area, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
    g_signal_connect(area, "draw", G_CALLBACK(avatar_draw), NULL);
    return area;
}

void fg_avatar_set_pixbuf(GtkWidget *avatar, GdkPixbuf *picture, const char *real_name) {
    Avatar *a = g_object_get_data(G_OBJECT(avatar), "fg-avatar");
    if (!a) return;
    g_clear_object(&a->picture);
    if (picture) a->picture = g_object_ref(picture);
    g_free(a->real_name);
    a->real_name = g_strdup(real_name);
    gtk_widget_queue_draw(avatar);
}

void fg_avatar_set(GtkWidget *avatar, const char *icon_file, const char *real_name) {
    Avatar *a = g_object_get_data(G_OBJECT(avatar), "fg-avatar");
    if (!a) return;
    g_autoptr(GdkPixbuf) picture = NULL;
    if (icon_file && *icon_file && g_file_test(icon_file, G_FILE_TEST_IS_REGULAR)) {
        int scale = gtk_widget_get_scale_factor(avatar);
        int px = MAX(a->size * MAX(scale, 2), 96);
        picture = gdk_pixbuf_new_from_file_at_scale(icon_file, px, px, TRUE, NULL);
    }
    fg_avatar_set_pixbuf(avatar, picture, real_name);
}

/* ---- the chooser ---- */

typedef struct {
    GtkWidget *dialog, *stack, *preview, *save, *grid, *remove, *back;
    GtkWidget *crop_area, *zoom, *camera_area, *camera_message, *shutter;
    char *real_name;
    GdkPixbuf *chosen; /* the square picture to save, or NULL */
    gboolean remove_chosen;
    /* moving and scaling a picture inside the circle */
    GdkPixbuf *source;
    double zoom_value, offset_x, offset_y; /* offset of the circle's centre from the picture's, in its pixels */
    double drag_x, drag_y, drag_offset_x, drag_offset_y;
    gboolean dragging;
    FgPictureDone done;
    gpointer data;
    GDestroyNotify destroy;
#ifdef HAVE_GSTREAMER
    GstElement *pipeline;
    guint bus_watch;
    GdkPixbuf *frame;
#endif
} Chooser;

#define CROP_VIEW 340
#define CROP_CIRCLE 280

static void camera_stop(Chooser *c);

static void chooser_free(gpointer data) {
    Chooser *c = data;
    camera_stop(c);
    g_clear_object(&c->chosen);
    g_clear_object(&c->source);
    g_free(c->real_name);
    if (c->destroy) c->destroy(c->data);
    g_free(c);
}

static void set_page(Chooser *c, const char *page) {
    gtk_stack_set_visible_child_name(GTK_STACK(c->stack), page);
    gboolean gallery = g_str_equal(page, "gallery");
    gtk_widget_set_visible(c->back, !gallery);
    const char *title = gallery ? "Choose a Picture" : g_str_equal(page, "crop") ? "Move and Scale" : "Take a Photo";
    gtk_window_set_title(GTK_WINDOW(c->dialog), title);
    if (g_str_equal(page, "camera")) gtk_widget_set_sensitive(c->save, FALSE);
    else if (g_str_equal(page, "crop")) gtk_widget_set_sensitive(c->save, TRUE);
    else gtk_widget_set_sensitive(c->save, c->chosen || c->remove_chosen);
    if (!g_str_equal(page, "camera")) camera_stop(c);
}

static void choose(Chooser *c, GdkPixbuf *picture) {
    g_clear_object(&c->chosen);
    c->chosen = picture;
    c->remove_chosen = FALSE;
    fg_avatar_set_pixbuf(c->preview, picture, c->real_name);
    gtk_widget_set_sensitive(c->save, TRUE);
}

static void tile_activated(GtkFlowBox *box, GtkFlowBoxChild *child, gpointer data) {
    (void)box;
    Chooser *c = data;
    GtkWidget *tile = gtk_bin_get_child(GTK_BIN(child));
    const char *file = g_object_get_data(G_OBJECT(tile), "fg-file");
    if (file) {
        g_autoptr(GError) error = NULL;
        GdkPixbuf *face = gdk_pixbuf_new_from_file_at_scale(file, PICTURE_SIZE, PICTURE_SIZE, TRUE, &error);
        if (!face) return;
        /* Faces are square already; scale them to cover the square all the same. */
        GdkPixbuf *square = gdk_pixbuf_scale_simple(face, PICTURE_SIZE, PICTURE_SIZE, GDK_INTERP_BILINEAR);
        g_object_unref(face);
        choose(c, square);
        return;
    }
    int kind = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(tile), "fg-kind"));
    int index = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(tile), "fg-index"));
    choose(c, render(kind, index, c->real_name));
}

static void add_tile(Chooser *c, GdkPixbuf *thumb, const char *spoken, int kind, int index, const char *file) {
    GtkWidget *tile = fg_avatar_new(56);
    fg_avatar_set_pixbuf(tile, thumb, c->real_name);
    g_object_set_data(G_OBJECT(tile), "fg-kind", GINT_TO_POINTER(kind));
    g_object_set_data(G_OBJECT(tile), "fg-index", GINT_TO_POINTER(index));
    if (file) g_object_set_data_full(G_OBJECT(tile), "fg-file", g_strdup(file), g_free);
    gtk_flow_box_insert(GTK_FLOW_BOX(c->grid), tile, -1);
    GtkWidget *child = gtk_widget_get_parent(tile);
    atk_object_set_name(gtk_widget_get_accessible(child), spoken);
    gtk_widget_set_tooltip_text(child, spoken);
}

static void fill_gallery(Chooser *c) {
    for (guint i = 0; i < G_N_ELEMENTS(tints); i++) {
        g_autoptr(GdkPixbuf) thumb = render(0, (int)i, c->real_name);
        g_autofree char *spoken = g_strdup_printf("Initials on %s", tints[i].name);
        add_tile(c, thumb, spoken, 0, (int)i, NULL);
    }
    if (emoji_available()) {
        for (guint i = 0; i < G_N_ELEMENTS(emoji); i++) {
            g_autoptr(GdkPixbuf) thumb = render(1, (int)i, c->real_name);
            add_tile(c, thumb, emoji[i], 1, (int)i, NULL);
        }
    }
    GDir *dir = g_dir_open(FACES_DIR, 0, NULL);
    if (dir) {
        GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
        const char *name;
        while ((name = g_dir_read_name(dir)))
            if (g_str_has_suffix(name, ".jpg") || g_str_has_suffix(name, ".png")) g_ptr_array_add(names, g_strdup(name));
        g_dir_close(dir);
        g_ptr_array_sort(names, (GCompareFunc)g_strcmp0);
        for (guint i = 0; i < names->len && i < 24; i++) {
            const char *n = *(const char **)&names->pdata[i];
            g_autofree char *path = g_build_filename(FACES_DIR, n, NULL);
            g_autoptr(GdkPixbuf) thumb = gdk_pixbuf_new_from_file_at_scale(path, 112, 112, TRUE, NULL);
            if (!thumb) continue;
            g_autofree char *spoken = g_strndup(n, strlen(n) - 4);
            add_tile(c, thumb, spoken, 2, (int)i, path);
        }
        g_ptr_array_unref(names);
    }
}

/* ---- move and scale ---- */

static double base_scale(Chooser *c) {
    /* At zoom 1 the picture's shorter side just fills the circle. */
    return CROP_CIRCLE / (double)MIN(gdk_pixbuf_get_width(c->source), gdk_pixbuf_get_height(c->source));
}

static void clamp_offset(Chooser *c) {
    double scale = base_scale(c) * c->zoom_value;
    double half = CROP_CIRCLE / 2.0 / scale; /* the circle's radius in the picture's pixels */
    double max_x = gdk_pixbuf_get_width(c->source) / 2.0 - half;
    double max_y = gdk_pixbuf_get_height(c->source) / 2.0 - half;
    c->offset_x = CLAMP(c->offset_x, -MAX(max_x, 0), MAX(max_x, 0));
    c->offset_y = CLAMP(c->offset_y, -MAX(max_y, 0), MAX(max_y, 0));
}

static gboolean crop_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Chooser *c = data;
    if (!c->source) return FALSE;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    double cx = w / 2, cy = h / 2;
    double scale = base_scale(c) * c->zoom_value;
    double pw = gdk_pixbuf_get_width(c->source), ph = gdk_pixbuf_get_height(c->source);
    cairo_save(cr);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_set_source_rgb(cr, 0.11, 0.11, 0.12);
    cairo_fill(cr);
    cairo_translate(cr, cx - (pw / 2 + c->offset_x) * scale, cy - (ph / 2 + c->offset_y) * scale);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, c->source, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_new_path(cr);
    /* Dim everything outside the circle. */
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_arc(cr, cx, cy, CROP_CIRCLE / 2.0, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_fill(cr);
    cairo_arc(cr, cx, cy, CROP_CIRCLE / 2.0, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.85);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return FALSE;
}

static gboolean crop_press(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget;
    Chooser *c = data;
    if (event->button != 1) return FALSE;
    c->dragging = TRUE;
    c->drag_x = event->x;
    c->drag_y = event->y;
    c->drag_offset_x = c->offset_x;
    c->drag_offset_y = c->offset_y;
    return TRUE;
}

static gboolean crop_release(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget; (void)event;
    ((Chooser *)data)->dragging = FALSE;
    return TRUE;
}

static gboolean crop_motion(GtkWidget *widget, GdkEventMotion *event, gpointer data) {
    Chooser *c = data;
    if (!c->dragging || !c->source) return FALSE;
    double scale = base_scale(c) * c->zoom_value;
    c->offset_x = c->drag_offset_x - (event->x - c->drag_x) / scale;
    c->offset_y = c->drag_offset_y - (event->y - c->drag_y) / scale;
    clamp_offset(c);
    gtk_widget_queue_draw(widget);
    return TRUE;
}

static gboolean crop_scroll(GtkWidget *widget, GdkEventScroll *event, gpointer data) {
    (void)widget;
    Chooser *c = data;
    double dx = 0, dy = 0;
    if (event->direction == GDK_SCROLL_UP) dy = -1;
    else if (event->direction == GDK_SCROLL_DOWN) dy = 1;
    else if (event->direction == GDK_SCROLL_SMOOTH) gdk_event_get_scroll_deltas((GdkEvent *)event, &dx, &dy);
    GtkAdjustment *adj = gtk_range_get_adjustment(GTK_RANGE(c->zoom));
    gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) - dy * 0.15);
    return TRUE;
}

static gboolean crop_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    Chooser *c = data;
    double step = 12 / (base_scale(c) * c->zoom_value);
    switch (event->keyval) {
    case GDK_KEY_Left: c->offset_x -= step; break;
    case GDK_KEY_Right: c->offset_x += step; break;
    case GDK_KEY_Up: c->offset_y -= step; break;
    case GDK_KEY_Down: c->offset_y += step; break;
    case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add:
        gtk_range_set_value(GTK_RANGE(c->zoom), c->zoom_value + 0.15);
        return TRUE;
    case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
        gtk_range_set_value(GTK_RANGE(c->zoom), c->zoom_value - 0.15);
        return TRUE;
    default: return FALSE;
    }
    clamp_offset(c);
    gtk_widget_queue_draw(widget);
    return TRUE;
}

static void zoom_changed(GtkRange *range, gpointer data) {
    Chooser *c = data;
    c->zoom_value = gtk_range_get_value(range);
    if (!c->source) return;
    clamp_offset(c);
    gtk_widget_queue_draw(c->crop_area);
}

static void start_crop(Chooser *c, GdkPixbuf *source) {
    g_clear_object(&c->source);
    c->source = g_object_ref(source);
    c->offset_x = c->offset_y = 0;
    c->zoom_value = 1;
    gtk_range_set_value(GTK_RANGE(c->zoom), 1);
    set_page(c, "crop");
    gtk_widget_grab_focus(c->crop_area);
    gtk_widget_queue_draw(c->crop_area);
}

static GdkPixbuf *cropped(Chooser *c) {
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, PICTURE_SIZE, PICTURE_SIZE);
    cairo_t *cr = cairo_create(surface);
    double scale = base_scale(c) * c->zoom_value * PICTURE_SIZE / CROP_CIRCLE;
    double pw = gdk_pixbuf_get_width(c->source), ph = gdk_pixbuf_get_height(c->source);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_translate(cr, PICTURE_SIZE / 2.0 - (pw / 2 + c->offset_x) * scale,
                    PICTURE_SIZE / 2.0 - (ph / 2 + c->offset_y) * scale);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, c->source, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    cairo_destroy(cr);
    GdkPixbuf *out = gdk_pixbuf_get_from_surface(surface, 0, 0, PICTURE_SIZE, PICTURE_SIZE);
    cairo_surface_destroy(surface);
    return out;
}

static void file_chosen(GtkNativeDialog *native, int response, gpointer data) {
    Chooser *c = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(native));
        g_autoptr(GError) error = NULL;
        /* Large photos are read at a size that still crops well. */
        g_autoptr(GdkPixbuf) loaded = path ? gdk_pixbuf_new_from_file_at_scale(path, 2048, 2048, TRUE, &error) : NULL;
        g_autoptr(GdkPixbuf) upright = loaded ? gdk_pixbuf_apply_embedded_orientation(loaded) : NULL;
        if (upright) {
            start_crop(c, upright);
        } else {
            GtkWidget *alert = gtk_message_dialog_new(GTK_WINDOW(c->dialog), GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
                                                      GTK_BUTTONS_CLOSE, "This picture could not be opened.");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(alert), "%s",
                                                     error ? error->message : "Choose a JPEG, PNG or WebP picture.");
            gtk_dialog_run(GTK_DIALOG(alert));
            gtk_widget_destroy(alert);
        }
    }
    g_object_unref(native);
}

static void choose_file(GtkButton *button, gpointer data) {
    (void)button;
    Chooser *c = data;
    GtkFileChooserNative *native = gtk_file_chooser_native_new("Choose a Picture", GTK_WINDOW(c->dialog),
                                                               GTK_FILE_CHOOSER_ACTION_OPEN, "Open", "Cancel");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Pictures");
    gtk_file_filter_add_pixbuf_formats(filter);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(native), filter);
    g_autofree char *pictures = g_strdup(g_get_user_special_dir(G_USER_DIRECTORY_PICTURES));
    if (pictures) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(native), pictures);
    g_signal_connect(native, "response", G_CALLBACK(file_chosen), c);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(native));
}

static void remove_picture(GtkButton *button, gpointer data) {
    (void)button;
    Chooser *c = data;
    g_clear_object(&c->chosen);
    c->remove_chosen = TRUE;
    fg_avatar_set_pixbuf(c->preview, NULL, c->real_name);
    gtk_flow_box_unselect_all(GTK_FLOW_BOX(c->grid));
    gtk_widget_set_sensitive(c->save, TRUE);
}

/* ---- the camera ---- */

#ifdef HAVE_GSTREAMER
typedef struct {
    Chooser *chooser;
    GdkPixbuf *frame;
} Frame;

static gboolean show_frame(gpointer data) {
    Frame *f = data;
    Chooser *c = f->chooser;
    if (c->pipeline) {
        g_clear_object(&c->frame);
        c->frame = f->frame;
        f->frame = NULL;
        gtk_widget_set_sensitive(c->shutter, TRUE);
        gtk_widget_hide(c->camera_message);
        gtk_widget_queue_draw(c->camera_area);
    }
    g_clear_object(&f->frame);
    g_free(f);
    return G_SOURCE_REMOVE;
}

static GstFlowReturn new_sample(GstAppSink *sink, gpointer data) {
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;
    GstVideoInfo info;
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (gst_video_info_from_caps(&info, gst_sample_get_caps(sample)) && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        int w = GST_VIDEO_INFO_WIDTH(&info), h = GST_VIDEO_INFO_HEIGHT(&info);
        int stride = GST_VIDEO_INFO_PLANE_STRIDE(&info, 0);
        GdkPixbuf *frame = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, w, h);
        guchar *pixels = gdk_pixbuf_get_pixels(frame);
        int out_stride = gdk_pixbuf_get_rowstride(frame);
        /* Mirrored, as people expect to see themselves. */
        int rows = map.size >= (gsize)w * 3 ? (int)MIN((gsize)h, (map.size - (gsize)w * 3) / (gsize)stride + 1) : 0;
        for (int y = 0; y < rows; y++) {
            const guchar *in = map.data + (gsize)y * stride;
            guchar *out = pixels + (gsize)y * out_stride;
            for (int x = 0; x < w; x++) memcpy(out + (gsize)(w - 1 - x) * 3, in + (gsize)x * 3, 3);
        }
        gst_buffer_unmap(buffer, &map);
        Frame *f = g_new0(Frame, 1);
        f->chooser = data;
        f->frame = frame;
        g_main_context_invoke(NULL, show_frame, f);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static gboolean camera_bus(GstBus *bus, GstMessage *message, gpointer data) {
    (void)bus;
    Chooser *c = data;
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        g_autoptr(GError) error = NULL;
        gst_message_parse_error(message, &error, NULL);
        g_autofree char *text = g_strdup_printf("The camera could not be started.\n%s", error ? error->message : "");
        gtk_label_set_text(GTK_LABEL(c->camera_message), text);
        gtk_widget_show(c->camera_message);
        gtk_widget_set_sensitive(c->shutter, FALSE);
        camera_stop(c);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}
#endif

static void camera_stop(Chooser *c) {
#ifdef HAVE_GSTREAMER
    if (c->pipeline) {
        gst_element_set_state(c->pipeline, GST_STATE_NULL);
        gst_object_unref(c->pipeline);
        c->pipeline = NULL;
    }
    if (c->bus_watch) g_source_remove(c->bus_watch);
    c->bus_watch = 0;
#else
    (void)c;
#endif
}

#ifdef HAVE_GSTREAMER
static void camera_start(Chooser *c) {
    camera_stop(c);
    g_clear_object(&c->frame);
    gtk_label_set_text(GTK_LABEL(c->camera_message), "Starting the camera…");
    gtk_widget_show(c->camera_message);
    gtk_widget_set_sensitive(c->shutter, FALSE);
    /* STILLO_CAMERA_PIPELINE lets a test use a pattern instead of a real camera; it must end in appsink name=sink. */
    const char *description = g_getenv("STILLO_CAMERA_PIPELINE");
    if (!description || !*description)
        description = "v4l2src ! videoconvert ! videoscale ! video/x-raw,format=RGB,width=640,height=480,"
                      "pixel-aspect-ratio=1/1 ! appsink name=sink max-buffers=1 drop=true sync=false";
    g_autoptr(GError) error = NULL;
    c->pipeline = gst_parse_launch(description, &error);
    GstElement *sink = c->pipeline ? gst_bin_get_by_name(GST_BIN(c->pipeline), "sink") : NULL;
    if (!c->pipeline || !sink) {
        g_autofree char *text = g_strdup_printf("The camera could not be started.\n%s",
                                                error ? error->message : "GStreamer's video plugins are missing.");
        gtk_label_set_text(GTK_LABEL(c->camera_message), text);
        if (sink) gst_object_unref(sink);
        camera_stop(c);
        return;
    }
    GstAppSinkCallbacks callbacks = {.new_sample = new_sample};
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, c, NULL);
    gst_object_unref(sink);
    GstBus *bus = gst_element_get_bus(c->pipeline);
    c->bus_watch = gst_bus_add_watch(bus, camera_bus, c);
    gst_object_unref(bus);
    if (gst_element_set_state(c->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gtk_label_set_text(GTK_LABEL(c->camera_message), "No camera was found, or another app is using it.");
        camera_stop(c);
    }
}

static gboolean camera_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Chooser *c = data;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_set_source_rgb(cr, 0.11, 0.11, 0.12);
    cairo_fill(cr);
    if (!c->frame) return FALSE;
    double fw = gdk_pixbuf_get_width(c->frame), fh = gdk_pixbuf_get_height(c->frame);
    double scale = MAX(w / fw, h / fh);
    cairo_save(cr);
    cairo_translate(cr, (w - fw * scale) / 2, (h - fh * scale) / 2);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, c->frame, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    /* Where the round picture will be. */
    cairo_new_path(cr);
    cairo_arc(cr, w / 2, h / 2, MIN(w, h) * 0.42, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.7);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return FALSE;
}

static void take_photo(GtkButton *button, gpointer data) {
    (void)button;
    Chooser *c = data;
    if (!c->frame) return;
    g_autoptr(GdkPixbuf) photo = g_object_ref(c->frame);
    camera_stop(c);
    start_crop(c, photo);
}

static void open_camera(GtkButton *button, gpointer data) {
    (void)button;
    Chooser *c = data;
    set_page(c, "camera");
    camera_start(c);
}
#endif

static void go_back(GtkButton *button, gpointer data) {
    (void)button;
    set_page(data, "gallery");
}

static void response(GtkDialog *dialog, int id, gpointer data) {
    Chooser *c = data;
    if (id == GTK_RESPONSE_ACCEPT) {
        const char *page = gtk_stack_get_visible_child_name(GTK_STACK(c->stack));
        if (g_str_equal(page, "crop") && c->source) {
            g_autoptr(GdkPixbuf) picture = cropped(c);
            c->done(picture, FALSE, c->data);
        } else if (c->chosen || c->remove_chosen) {
            c->done(c->chosen, c->remove_chosen, c->data);
        }
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static GtkWidget *pill(const char *icon, const char *text) {
    GtkWidget *button = gtk_button_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(box), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new(text), FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), box);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-pill");
    atk_object_set_name(gtk_widget_get_accessible(button), text);
    return button;
}

void fg_picture_dialog(GtkWindow *parent, const char *real_name, const char *icon_file, FgPictureDone done,
                       gpointer data, GDestroyNotify destroy) {
#ifdef HAVE_GSTREAMER
    gst_init(NULL, NULL);
#endif
    Chooser *c = g_new0(Chooser, 1);
    c->real_name = g_strdup(real_name);
    c->done = done;
    c->data = data;
    c->destroy = destroy;
    c->zoom_value = 1;
    c->dialog = g_object_new(GTK_TYPE_DIALOG, "use-header-bar", TRUE, "transient-for", parent, "modal", TRUE,
                             "title", "Choose a Picture", "resizable", FALSE, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->dialog), "fg-picture-dialog");
    g_object_set_data_full(G_OBJECT(c->dialog), "fg-chooser", c, chooser_free);
    gtk_dialog_add_button(GTK_DIALOG(c->dialog), "Cancel", GTK_RESPONSE_CANCEL);
    c->save = gtk_dialog_add_button(GTK_DIALOG(c->dialog), "Save", GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->save), "suggested-action");
    gtk_widget_set_sensitive(c->save, FALSE);
    GtkWidget *header = gtk_dialog_get_header_bar(GTK_DIALOG(c->dialog));
    c->back = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_BUTTON);
    atk_object_set_name(gtk_widget_get_accessible(c->back), "Back to the pictures");
    g_signal_connect(c->back, "clicked", G_CALLBACK(go_back), c);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), c->back);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(c->dialog));
    c->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(c->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(c->stack), 160);
    gtk_box_pack_start(GTK_BOX(content), c->stack, TRUE, TRUE, 0);

    /* The gallery: the picture now, the suggestions and the other ways to get one. */
    GtkWidget *gallery = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(gallery), 20);
    c->preview = fg_avatar_new(112);
    fg_avatar_set(c->preview, icon_file, real_name);
    gtk_box_pack_start(GTK_BOX(gallery), c->preview, FALSE, FALSE, 0);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(actions, GTK_ALIGN_CENTER);
    GtkWidget *file = pill("folder-pictures-symbolic", "Choose File…");
    g_signal_connect(file, "clicked", G_CALLBACK(choose_file), c);
    gtk_box_pack_start(GTK_BOX(actions), file, FALSE, FALSE, 0);
#ifdef HAVE_GSTREAMER
    GtkWidget *camera = pill("camera-photo-symbolic", "Take Photo…");
    g_signal_connect(camera, "clicked", G_CALLBACK(open_camera), c);
    gtk_box_pack_start(GTK_BOX(actions), camera, FALSE, FALSE, 0);
#endif
    if (icon_file && *icon_file && g_file_test(icon_file, G_FILE_TEST_IS_REGULAR)) {
        c->remove = pill("edit-delete-symbolic", "Remove");
        g_signal_connect(c->remove, "clicked", G_CALLBACK(remove_picture), c);
        gtk_box_pack_start(GTK_BOX(actions), c->remove, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(gallery), actions, FALSE, FALSE, 0);
    GtkWidget *caption = gtk_label_new("Suggestions");
    gtk_label_set_xalign(GTK_LABEL(caption), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-group-title");
    gtk_box_pack_start(GTK_BOX(gallery), caption, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 232);
    gtk_widget_set_size_request(scroll, 476, -1);
    gtk_style_context_add_class(gtk_widget_get_style_context(scroll), "fg-card");
    c->grid = gtk_flow_box_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(c->grid), "fg-avatar-grid");
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(c->grid), 6);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(c->grid), 6);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(c->grid), TRUE);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(c->grid), 2);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(c->grid), 2);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(c->grid), TRUE);
    g_signal_connect(c->grid, "child-activated", G_CALLBACK(tile_activated), c);
    gtk_container_add(GTK_CONTAINER(scroll), c->grid);
    gtk_box_pack_start(GTK_BOX(gallery), scroll, TRUE, TRUE, 0);
    fill_gallery(c);
    gtk_stack_add_named(GTK_STACK(c->stack), gallery, "gallery");

    /* Move and scale. */
    GtkWidget *crop = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(crop), 20);
    c->crop_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(c->crop_area, CROP_VIEW, CROP_VIEW);
    gtk_widget_set_halign(c->crop_area, GTK_ALIGN_CENTER);
    gtk_widget_set_can_focus(c->crop_area, TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->crop_area), "fg-crop");
    atk_object_set_name(gtk_widget_get_accessible(c->crop_area), "Picture; drag or use the arrow keys to move it");
    gtk_widget_add_events(c->crop_area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                                            GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK | GDK_KEY_PRESS_MASK);
    g_signal_connect(c->crop_area, "draw", G_CALLBACK(crop_draw), c);
    g_signal_connect(c->crop_area, "button-press-event", G_CALLBACK(crop_press), c);
    g_signal_connect(c->crop_area, "button-release-event", G_CALLBACK(crop_release), c);
    g_signal_connect(c->crop_area, "motion-notify-event", G_CALLBACK(crop_motion), c);
    g_signal_connect(c->crop_area, "scroll-event", G_CALLBACK(crop_scroll), c);
    g_signal_connect(c->crop_area, "key-press-event", G_CALLBACK(crop_key), c);
    gtk_box_pack_start(GTK_BOX(crop), c->crop_area, FALSE, FALSE, 0);
    GtkWidget *zoom_line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_size_request(zoom_line, 280, -1);
    gtk_widget_set_halign(zoom_line, GTK_ALIGN_CENTER);
    GtkWidget *small = gtk_image_new_from_icon_name("image-x-generic-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(small), 11);
    gtk_style_context_add_class(gtk_widget_get_style_context(small), "fg-slider-icon");
    gtk_box_pack_start(GTK_BOX(zoom_line), small, FALSE, FALSE, 0);
    c->zoom = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, 4, 0.01);
    gtk_scale_set_draw_value(GTK_SCALE(c->zoom), FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->zoom), "fg-slider");
    atk_object_set_name(gtk_widget_get_accessible(c->zoom), "Zoom");
    g_signal_connect(c->zoom, "value-changed", G_CALLBACK(zoom_changed), c);
    gtk_box_pack_start(GTK_BOX(zoom_line), c->zoom, TRUE, TRUE, 0);
    GtkWidget *large = gtk_image_new_from_icon_name("image-x-generic-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(large), 18);
    gtk_style_context_add_class(gtk_widget_get_style_context(large), "fg-slider-icon");
    gtk_box_pack_start(GTK_BOX(zoom_line), large, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(crop), zoom_line, FALSE, FALSE, 0);
    GtkWidget *hint = gtk_label_new("Drag to move the picture inside the circle.");
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-detail");
    gtk_box_pack_start(GTK_BOX(crop), hint, FALSE, FALSE, 0);
    gtk_stack_add_named(GTK_STACK(c->stack), crop, "crop");

#ifdef HAVE_GSTREAMER
    GtkWidget *cam = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(cam), 20);
    GtkWidget *overlay = gtk_overlay_new();
    c->camera_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(c->camera_area, 400, 300);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->camera_area), "fg-crop");
    g_signal_connect(c->camera_area, "draw", G_CALLBACK(camera_draw), c);
    gtk_container_add(GTK_CONTAINER(overlay), c->camera_area);
    c->camera_message = gtk_label_new("");
    gtk_label_set_justify(GTK_LABEL(c->camera_message), GTK_JUSTIFY_CENTER);
    gtk_label_set_line_wrap(GTK_LABEL(c->camera_message), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(c->camera_message), 40);
    gtk_style_context_add_class(gtk_widget_get_style_context(c->camera_message), "fg-camera-message");
    gtk_widget_set_no_show_all(c->camera_message, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), c->camera_message);
    gtk_box_pack_start(GTK_BOX(cam), overlay, FALSE, FALSE, 0);
    c->shutter = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(c->shutter), "fg-shutter");
    gtk_widget_set_halign(c->shutter, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(c->shutter, "Take Photo");
    atk_object_set_name(gtk_widget_get_accessible(c->shutter), "Take Photo");
    g_signal_connect(c->shutter, "clicked", G_CALLBACK(take_photo), c);
    gtk_box_pack_start(GTK_BOX(cam), c->shutter, FALSE, FALSE, 0);
    gtk_stack_add_named(GTK_STACK(c->stack), cam, "camera");
#endif

    g_signal_connect(c->dialog, "response", G_CALLBACK(response), c);
    gtk_widget_show_all(c->dialog);
    set_page(c, "gallery");
}
