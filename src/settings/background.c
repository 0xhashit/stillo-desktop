#define _DEFAULT_SOURCE /* realpath */
/* Settings > Appearance > Background: a live preview, a grid of pictures, and where and how they show.
 * The shell repaints the wallpaper as soon as org.stillo.desktop.background changes, on Wayland and Xorg. */
#include "../core/appearance.h"
#include "settings.h"
#include "background.h"
#include "dynamic.h"
#include "display.h"
#include <gdk/gdkwayland.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *path;
    GdkPixbuf *thumb;
    int real_w, real_h;
    gboolean loading, failed;
    GPtrArray *waiting; /* widgets to redraw once it is loaded */
} Picture;

typedef struct {
    char *connector, *label;
    double width, height, scale; /* logical size and scale of the display */
} Screen;

typedef struct {
    GSettings *settings, *interface;
    GtkWidget *previews[2], *grid, *reset_row, *reset_line, *fit_buttons[4], *variant_buttons[3], *color;
    GPtrArray *screens;
    char *connector; /* the display being edited, or NULL for all */
    int variant;     /* 0 both, 1 light, 2 dark */
    gboolean updating;
    /* The dynamic wallpaper rows, shown while a dynamic set is chosen. */
    GtkWidget *dynamic_section, *mode_buttons[2], *timing_buttons[2], *place, *sun_label, *preview_scale;
    GtkWidget *timing_row, *place_row, *sun_row, *preview_row;
    int preview_minutes; /* the clock time the previews show, or -1 for now */
    guint minute_timer;
    GtkWidget *card;
} Editor;

static GHashTable *pictures; /* path -> Picture, kept while Settings runs so rebuilt pages appear at once */
enum { THUMB_WIDTH = 440, THUMB_HEIGHT = 280 };

/* ---- Loading pictures off the main thread ---- */

typedef struct {
    GdkPixbuf *thumb;
    int w, h;
} Loaded;

static void loaded_free(gpointer data) {
    Loaded *l = data;
    g_clear_object(&l->thumb);
    g_free(l);
}

static void load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)cancel;
    const char *path = data;
    Loaded *l = g_new0(Loaded, 1);
    gdk_pixbuf_get_file_info(path, &l->w, &l->h);
    g_autoptr(GdkPixbuf) raw = gdk_pixbuf_new_from_file_at_scale(path, THUMB_WIDTH, THUMB_HEIGHT * 4, TRUE, NULL);
    if (raw) {
        l->thumb = gdk_pixbuf_apply_embedded_orientation(raw);
        /* An orientation tag swaps the file's own width and height. */
        if (l->thumb && (gdk_pixbuf_get_width(l->thumb) > gdk_pixbuf_get_height(l->thumb)) != (l->w > l->h)) {
            int t = l->w; l->w = l->h; l->h = t;
        }
    }
    g_task_return_pointer(task, l, loaded_free);
}

static void load_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    Picture *p = data;
    Loaded *l = g_task_propagate_pointer(G_TASK(result), NULL);
    p->loading = FALSE;
    if (l && l->thumb) {
        p->thumb = g_steal_pointer(&l->thumb);
        p->real_w = l->w > 0 ? l->w : gdk_pixbuf_get_width(p->thumb);
        p->real_h = l->h > 0 ? l->h : gdk_pixbuf_get_height(p->thumb);
    } else {
        p->failed = TRUE;
    }
    if (l) loaded_free(l);
    for (guint i = 0; i < p->waiting->len; i++) gtk_widget_queue_draw(g_ptr_array_index(p->waiting, i));
    g_ptr_array_set_size(p->waiting, 0);
}

static void forget_widget(gpointer data, GObject *gone) {
    g_ptr_array_remove(((Picture *)data)->waiting, gone);
}

static void picture_free(gpointer data) {
    Picture *p = data;
    g_free(p->path);
    g_clear_object(&p->thumb);
    g_ptr_array_unref(p->waiting);
    g_free(p);
}

/* The picture for a file, loading it when needed; widget is redrawn when it arrives. */
static Picture *picture_for(const char *path, GtkWidget *widget) {
    if (!pictures) pictures = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, picture_free);
    Picture *p = g_hash_table_lookup(pictures, path);
    if (!p) {
        p = g_new0(Picture, 1);
        p->path = g_strdup(path);
        p->waiting = g_ptr_array_new();
        g_hash_table_insert(pictures, p->path, p);
    }
    if (!p->thumb && !p->failed) {
        if (widget && !g_ptr_array_find(p->waiting, widget, NULL)) {
            g_ptr_array_add(p->waiting, widget);
            g_object_weak_ref(G_OBJECT(widget), forget_widget, p);
        }
        if (!p->loading) {
            p->loading = TRUE;
            GTask *task = g_task_new(NULL, NULL, load_done, p);
            g_task_set_task_data(task, g_strdup(path), g_free);
            g_task_run_in_thread(task, load_thread);
            g_object_unref(task);
        }
    }
    return p;
}

/* ---- Dynamic wallpapers ---- */

static GHashTable *decoding; /* .heic files being decoded -> the background card to redraw */
static void refresh(Editor *e);

static void decoded(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    char *path = data;
    g_autoptr(FgDynamic) d = fg_dynamic_load_finish(result, NULL);
    GtkWidget *card = g_hash_table_lookup(decoding, path);
    Editor *e = card ? g_object_get_data(G_OBJECT(card), "fg-background") : NULL;
    if (e) refresh(e);
    g_hash_table_remove(decoding, path);
}

/* The set in a file, or NULL for a still picture. A .heic seen for the first time is decoded in the
 * background (*pending), and the page redraws when it is ready. */
static FgDynamic *dynamic_for(Editor *e, const char *file, gboolean *pending) {
    if (pending) *pending = FALSE;
    if (!file || !fg_dynamic_candidate(file)) return NULL;
    g_autoptr(GError) error = NULL;
    FgDynamic *d = fg_dynamic_load(file, FALSE, &error);
    if (d || !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PENDING)) return d;
    if (pending) *pending = TRUE;
    if (!decoding) decoding = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    if (!g_hash_table_contains(decoding, file)) {
        char *key = g_strdup(file);
        g_hash_table_insert(decoding, key, g_object_ref(e->card));
        fg_dynamic_load_async(key, NULL, decoded, key);
    }
    return NULL;
}

static gboolean is_dynamic_set(Editor *e, const char *choice) {
    if (!choice || !*choice || g_str_equal(choice, FG_BACKGROUND_SOLID)) return FALSE;
    g_autofree char *file = g_str_has_prefix(choice, "/") ? g_strdup(choice) : g_filename_from_uri(choice, NULL, NULL);
    gboolean pending = FALSE;
    g_autoptr(FgDynamic) d = dynamic_for(e, file, &pending);
    return pending || (d && fg_dynamic_files(d)->len > 1);
}

/* The standard-day time the previews show: now, or the clock time picked under Preview. */
static double preview_time(Editor *e, const FgDynamicPrefs *prefs) {
    if (e->preview_minutes < 0) return -1;
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autoptr(GDateTime) at = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
        g_date_time_get_day_of_month(now), e->preview_minutes / 60, e->preview_minutes % 60, 0);
    return fg_dynamic_standard_time(at, prefs->timing, prefs->has_place, prefs->latitude, prefs->longitude);
}

/* ---- Choices ---- */

static GdkRGBA accent(GtkWidget *widget) {
    GdkRGBA color = {0.04, 0.52, 1.0, 1};
    gtk_style_context_lookup_color(gtk_widget_get_style_context(widget), "theme_selected_bg_color", &color);
    return color;
}

static gboolean session_dark(Editor *e) {
    return fg_background_dark(e->interface);
}

/* The variant the grid marks: the edited one, or the one on screen when editing both. */
static gboolean shown_dark(Editor *e) {
    return e->variant == 0 ? session_dark(e) : e->variant == 2;
}

static gboolean same_choice(const char *a, const char *b) {
    if (g_strcmp0(a, b) == 0) return TRUE;
    if (!a || !b || !*a || !*b || g_str_equal(a, FG_BACKGROUND_SOLID) || g_str_equal(b, FG_BACKGROUND_SOLID))
        return FALSE;
    g_autofree char *pa = g_filename_from_uri(a, NULL, NULL), *pb = g_filename_from_uri(b, NULL, NULL);
    return pa && pb && g_str_equal(pa, pb);
}

/* Several keys that change together are written through a separate, delayed GSettings object. Delaying the
 * editor's own object would be permanent: every later change on it (Use Shared Picture, Position, Color,
 * the dynamic wallpaper rows) would then wait for an apply that never comes and never reach the desktop. */
static GSettings *batch_begin(void) {
    GSettings *batch = fg_background_settings();
    g_settings_delay(batch);
    return batch;
}

static void batch_end(GSettings *batch) {
    g_settings_apply(batch);
    g_object_unref(batch);
}

static void set_map(Editor *e, GSettings *target, GHashTable *changes, gboolean clear_all) {
    g_autoptr(GVariant) old = g_settings_get_value(e->settings, "monitor-pictures");
    GVariantBuilder map;
    g_variant_builder_init(&map, G_VARIANT_TYPE("a{ss}"));
    if (!clear_all) {
        GVariantIter iter;
        const char *key, *value;
        g_variant_iter_init(&iter, old);
        while (g_variant_iter_next(&iter, "{&s&s}", &key, &value))
            if (!g_hash_table_contains(changes, key)) g_variant_builder_add(&map, "{ss}", key, value);
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, changes);
        while (g_hash_table_iter_next(&it, &k, &v))
            if (v) g_variant_builder_add(&map, "{ss}", (char *)k, (char *)v);
    }
    g_settings_set_value(target, "monitor-pictures", g_variant_builder_end(&map));
}

static void choose(Editor *e, const char *choice) {
    GSettings *batch = batch_begin();
    if (!e->connector) {
        /* Every display: a picture chosen here replaces pictures chosen for single displays. */
        if (e->variant != 2) g_settings_set_string(batch, "picture-uri", choice);
        if (e->variant != 1) g_settings_set_string(batch, "picture-uri-dark", choice);
        set_map(e, batch, NULL, TRUE);
    } else {
        g_autoptr(GHashTable) changes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        g_autofree char *dark_key = g_strconcat(e->connector, "@dark", NULL);
        g_autoptr(GVariant) map = g_settings_get_value(e->settings, "monitor-pictures");
        gboolean has_dark = g_variant_lookup(map, dark_key, "&s", NULL);
        if (e->variant == 0) {
            g_hash_table_insert(changes, g_strdup(e->connector), g_strdup(choice));
            g_hash_table_insert(changes, g_strdup(dark_key), NULL);
        } else if (e->variant == 1) {
            g_hash_table_insert(changes, g_strdup(e->connector), g_strdup(choice));
            /* The light entry also serves dark; keep dark as it was. */
            if (!has_dark)
                g_hash_table_insert(changes, g_strdup(dark_key), fg_background_choice(e->settings, e->connector, TRUE));
        } else {
            g_hash_table_insert(changes, g_strdup(dark_key), g_strdup(choice));
        }
        set_map(e, batch, changes, FALSE);
    }
    batch_end(batch);
}

static void reset_display(GtkButton *button, Editor *e) {
    (void)button;
    if (!e->connector) return;
    g_autoptr(GHashTable) changes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(changes, g_strdup(e->connector), NULL);
    g_hash_table_insert(changes, g_strconcat(e->connector, "@dark", NULL), NULL);
    set_map(e, e->settings, changes, FALSE);
}

static gboolean has_own_picture(Editor *e) {
    if (!e->connector) return FALSE;
    g_autoptr(GVariant) map = g_settings_get_value(e->settings, "monitor-pictures");
    g_autofree char *dark_key = g_strconcat(e->connector, "@dark", NULL);
    return g_variant_lookup(map, e->connector, "&s", NULL) || g_variant_lookup(map, dark_key, "&s", NULL);
}

/* ---- Drawing ---- */

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

/* Paint a choice into a w x h box that stands for a display of screen_w x screen_h at scale. */
static void paint_choice(Editor *e, GtkWidget *widget, cairo_t *cr, const char *choice, gboolean dark, FgFit fit,
                         double w, double h, double screen_w, double screen_h, double scale) {
    GdkRGBA color;
    fg_background_color(e->settings, &color);
    g_autofree char *file = fg_background_file(choice, dark);
    /* A dynamic set shows its picture for now, or for the time picked under Preview. */
    gboolean pending = FALSE;
    g_autoptr(FgDynamic) set = dynamic_for(e, file, &pending);
    const char *shown = file, *next = NULL;
    double blend = 0;
    if (set) {
        FgDynamicPrefs prefs;
        fg_dynamic_prefs_read(e->settings, &prefs);
        FgDynamicFrame frame;
        fg_dynamic_frame_now(set, &prefs, dark, preview_time(e, &prefs), &frame);
        fg_dynamic_prefs_clear(&prefs);
        shown = frame.from;
        next = frame.to;
        blend = frame.blend;
    }
    Picture *p = shown && !pending ? picture_for(shown, widget) : NULL;
    if (p && p->failed) p = picture_for(fg_background_builtin(dark), widget);
    Picture *q = next ? picture_for(next, widget) : NULL;
    cairo_save(cr);
    cairo_scale(cr, w / screen_w, h / screen_h);
    if (pending || (p && !p->thumb) || (q && !q->thumb && !q->failed)) {
        /* Still loading: a quiet placeholder rather than a flash of the color. */
        cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.18);
        cairo_paint(cr);
    } else {
        fg_background_paint(cr, p ? p->thumb : NULL, p ? p->real_w : 0, p ? p->real_h : 0,
                            fit, &color, screen_w, screen_h, scale);
        if (q && q->thumb && blend > 0) {
            cairo_push_group(cr);
            fg_background_paint(cr, q->thumb, q->real_w, q->real_h, fit, &color, screen_w, screen_h, scale);
            cairo_pop_group_to_source(cr);
            cairo_paint_with_alpha(cr, blend);
        }
    }
    cairo_restore(cr);
}

/* A small badge on a dynamic set's tile: a sun half over the horizon. */
static void dynamic_badge(cairo_t *cr, double x, double y) {
    double r = 10;
    cairo_arc(cr, x, y, r, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_set_line_width(cr, 1.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, x, y + 2.5, 3.6, G_PI, 2 * G_PI);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_move_to(cr, x - 6, y + 2.5);
    cairo_line_to(cr, x + 6, y + 2.5);
    cairo_stroke(cr);
    for (int i = 0; i < 5; i++) {
        double a = G_PI + i * G_PI / 4;
        cairo_move_to(cr, x + cos(a) * 5.4, y + 2.5 + sin(a) * 5.4);
        cairo_line_to(cr, x + cos(a) * 7.2, y + 2.5 + sin(a) * 7.2);
    }
    cairo_stroke(cr);
}

static Screen *edited_screen(Editor *e) {
    for (guint i = 0; i < e->screens->len; i++) {
        Screen *s = g_ptr_array_index(e->screens, i);
        if (!e->connector || g_strcmp0(s->connector, e->connector) == 0) return s;
    }
    return NULL;
}

static gboolean draw_preview(GtkWidget *widget, cairo_t *cr, Editor *e) {
    gboolean dark = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "dark"));
    Screen *screen = edited_screen(e);
    double sw = screen ? screen->width : 1920, sh = screen ? screen->height : 1080, scale = screen ? screen->scale : 1;
    double aw = gtk_widget_get_allocated_width(widget), ah = gtk_widget_get_allocated_height(widget);
    /* The display's shape, as large as fits, with room for the selection ring. */
    double fit = MIN((aw - 8) / sw, (ah - 8) / sh);
    double w = floor(sw * fit), h = floor(sh * fit), x = floor((aw - w) / 2), y = floor((ah - h) / 2);
    gboolean current = dark == session_dark(e);
    if (current) {
        GdkRGBA ring = accent(widget);
        rounded(cr, x - 3.5, y - 3.5, w + 7, h + 7, 12.5);
        gdk_cairo_set_source_rgba(cr, &ring);
        cairo_set_line_width(cr, 2.5);
        cairo_stroke(cr);
    }
    cairo_save(cr);
    rounded(cr, x, y, w, h, 9);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    g_autofree char *choice = fg_background_choice(e->settings, e->connector, dark);
    paint_choice(e, widget, cr, choice, dark, fg_background_fit(e->settings), w, h, sw, sh, scale);
    /* A hint of the top bar and dock, so the picture reads as a desktop. */
    double bar = MAX(5, h * 0.045);
    cairo_rectangle(cr, 0, 0, w, bar);
    cairo_set_source_rgba(cr, dark ? 0.09 : 0.97, dark ? 0.09 : 0.97, dark ? 0.10 : 0.98, 0.88);
    cairo_fill(cr);
    double dw = w * 0.30, dh = MAX(7, h * 0.075);
    rounded(cr, (w - dw) / 2, h - dh - h * 0.03, dw, dh, dh * 0.32);
    cairo_set_source_rgba(cr, dark ? 0.12 : 0.96, dark ? 0.12 : 0.96, dark ? 0.13 : 0.97, 0.82);
    cairo_fill(cr);
    cairo_restore(cr);
    rounded(cr, x + 0.5, y + 0.5, w - 1, h - 1, 8.5);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.18);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return TRUE;
}

static gboolean draw_tile(GtkWidget *widget, cairo_t *cr, Editor *e) {
    const char *choice = g_object_get_data(G_OBJECT(widget), "choice");
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    double inset = 4, tw = w - 2 * inset, th = h - 2 * inset;
    g_autofree char *current = fg_background_choice(e->settings, e->connector, shown_dark(e));
    gboolean selected = same_choice(choice, current);
    cairo_save(cr);
    rounded(cr, inset, inset, tw, th, 9);
    cairo_clip(cr);
    cairo_translate(cr, inset, inset);
    Screen *screen = edited_screen(e);
    double sw = screen ? screen->width : 1920, sh = screen ? screen->height : 1080, scale = screen ? screen->scale : 1;
    if (g_str_equal(choice, FG_BACKGROUND_DEFAULT)) {
        /* The default pair: light and dark halves on a diagonal. */
        paint_choice(e, widget, cr, choice, FALSE, FG_FIT_FILL, tw, th, sw, sh, scale);
        cairo_move_to(cr, tw * 0.62, 0);
        cairo_line_to(cr, tw, 0);
        cairo_line_to(cr, tw, th);
        cairo_line_to(cr, tw * 0.38, th);
        cairo_close_path(cr);
        cairo_clip(cr);
        paint_choice(e, widget, cr, choice, TRUE, FG_FIT_FILL, tw, th, sw, sh, scale);
    } else if (g_str_equal(choice, FG_BACKGROUND_SOLID)) {
        GdkRGBA color;
        fg_background_color(e->settings, &color);
        gdk_cairo_set_source_rgba(cr, &color);
        cairo_paint(cr);
    } else if (is_dynamic_set(e, choice)) {
        /* A dynamic set shows its picture for now, filled. */
        paint_choice(e, widget, cr, choice, shown_dark(e), FG_FIT_FILL, tw, th, sw, sh, scale);
        dynamic_badge(cr, 16, th - 16);
    } else {
        /* A picture tile shows the picture itself, filled, whatever the position setting. */
        g_autofree char *file = g_filename_from_uri(choice, NULL, NULL);
        Picture *p = file ? picture_for(file, widget) : NULL;
        if (p && p->thumb) {
            GdkRGBA black = {0, 0, 0, 1};
            fg_background_paint(cr, p->thumb, p->real_w, p->real_h, FG_FIT_FILL, &black, tw, th, 1);
        } else {
            cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, p && p->failed ? 0.30 : 0.16);
            cairo_paint(cr);
        }
    }
    cairo_restore(cr);
    rounded(cr, inset + 0.5, inset + 0.5, tw - 1, th - 1, 8.5);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.16);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    if (selected) {
        GdkRGBA ring = accent(widget);
        rounded(cr, 1.5, 1.5, w - 3, h - 3, 12);
        gdk_cairo_set_source_rgba(cr, &ring);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        /* A check badge in the corner. */
        double r = 10, cx = w - inset - r - 5, cy = inset + r + 5;
        cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
        gdk_cairo_set_source_rgba(cr, &ring);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);
        cairo_move_to(cr, cx - 4.5, cy + 0.2);
        cairo_line_to(cr, cx - 1.3, cy + 3.4);
        cairo_line_to(cr, cx + 4.6, cy - 3.2);
        cairo_set_line_width(cr, 2.2);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_stroke(cr);
    }
    return TRUE;
}

/* ---- The picture grid ---- */

static gboolean is_picture(const char *name) {
    static const char *const kinds[] = {".jpg", ".jpeg", ".png", ".webp", ".avif", ".jxl", ".svg", ".bmp", ".tif", ".tiff",
                                        ".heic", ".heif", ".xml"};
    g_autofree char *lower = g_ascii_strdown(name, -1);
    for (size_t i = 0; i < G_N_ELEMENTS(kinds); i++)
        if (g_str_has_suffix(lower, kinds[i])) return TRUE;
    return FALSE;
}

static GHashTable *hidden; /* pictures that belong to a dynamic set, during list_pictures */

static void scan(const char *dir, int depth, GPtrArray *found, GHashTable *seen) {
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    if (!listing) return;
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    const char *name;
    while ((name = g_dir_read_name(listing)))
        if (name[0] != '.') g_ptr_array_add(names, g_strdup(name));
    g_ptr_array_sort_values(names, (GCompareFunc)g_utf8_collate);
    for (guint i = 0; i < names->len && found->len < 240; i++) {
        g_autofree char *path = g_build_filename(dir, g_ptr_array_index(names, i), NULL);
        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            if (depth > 0) scan(path, depth - 1, found, seen);
            continue;
        }
        if (!is_picture(path)) continue;
        if (g_str_has_suffix(path, ".xml") || g_str_has_suffix(path, ".XML")) {
            /* Only GNOME background descriptions; their pictures are not listed on their own. */
            g_autoptr(FgDynamic) set = fg_dynamic_load(path, FALSE, NULL);
            if (!set) continue;
            const GPtrArray *files = fg_dynamic_files(set);
            for (guint f = 0; f < files->len; f++) {
                char *frame = realpath(g_ptr_array_index(files, f), NULL);
                if (frame) g_hash_table_add(hidden, frame);
            }
        }
        g_autofree char *real = realpath(path, NULL);
        const char *key = real ? real : path;
        if (g_hash_table_contains(seen, key)) continue;
        g_hash_table_add(seen, g_strdup(key));
        g_ptr_array_add(found, g_strdup(path));
    }
}

static char *added_dir(void) {
    return g_build_filename(g_get_user_data_dir(), "backgrounds", NULL);
}

/* Pictures on offer: the user's own first, then the system's, then any chosen file kept elsewhere. */
static GPtrArray *list_pictures(Editor *e) {
    GPtrArray *found = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    hidden = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_add(seen, g_strdup(fg_background_builtin(FALSE)));
    g_hash_table_add(seen, g_strdup(fg_background_builtin(TRUE)));
    const char *pictures_dir = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    g_autofree char *own = g_build_filename(pictures_dir ? pictures_dir : g_get_home_dir(),
                                            pictures_dir ? "Wallpapers" : "Pictures/Wallpapers", NULL);
    g_autofree char *added = added_dir();
    scan(added, 0, found, seen);
    scan(own, 1, found, seen);
    for (const char *const *dirs = g_get_system_data_dirs(); *dirs; dirs++) {
        g_autofree char *dir = g_build_filename(*dirs, "backgrounds", NULL);
        scan(dir, 2, found, seen);
    }
    g_autoptr(GVariant) map = g_settings_get_value(e->settings, "monitor-pictures");
    GVariantIter iter;
    const char *value;
    g_autoptr(GPtrArray) chosen = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(chosen, g_settings_get_string(e->settings, "picture-uri"));
    g_ptr_array_add(chosen, g_settings_get_string(e->settings, "picture-uri-dark"));
    g_variant_iter_init(&iter, map);
    while (g_variant_iter_next(&iter, "{&s&s}", NULL, &value)) g_ptr_array_add(chosen, g_strdup(value));
    for (guint i = 0; i < chosen->len; i++) {
        g_autofree char *path = g_filename_from_uri(g_ptr_array_index(chosen, i), NULL, NULL);
        if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR)) continue;
        g_autofree char *real = realpath(path, NULL);
        if (g_hash_table_contains(seen, real ? real : path)) continue;
        g_hash_table_add(seen, g_strdup(real ? real : path));
        g_ptr_array_insert(found, 0, g_steal_pointer(&path));
    }
    /* Sets first among the system's pictures would be nicer, but order follows the folders; drop frames. */
    for (guint i = found->len; i-- > 0;) {
        g_autofree char *real = realpath(g_ptr_array_index(found, i), NULL);
        if (real && g_hash_table_contains(hidden, real)) g_ptr_array_remove_index(found, i);
    }
    g_clear_pointer(&hidden, g_hash_table_unref);
    return found;
}

static char *title_of(const char *path) {
    g_autofree char *base = g_path_get_basename(path);
    char *dot = strrchr(base, '.');
    if (dot && dot != base) *dot = '\0';
    for (char *c = base; *c; c++)
        if (*c == '_' || *c == '-') *c = ' ';
    return g_steal_pointer(&base);
}

static void tile_activated(GtkFlowBox *box, GtkFlowBoxChild *child, Editor *e) {
    (void)box;
    const char *choice = g_object_get_data(G_OBJECT(child), "choice");
    if (choice) choose(e, choice);
}

static void add_tile(Editor *e, const char *choice, const char *title) {
    GtkWidget *child = gtk_flow_box_child_new();
    GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *art = gtk_drawing_area_new();
    gtk_widget_set_size_request(art, 152, 96);
    g_object_set_data_full(G_OBJECT(art), "choice", g_strdup(choice), g_free);
    g_signal_connect(art, "draw", G_CALLBACK(draw_tile), e);
    GtkWidget *caption = gtk_label_new(title);
    gtk_label_set_ellipsize(GTK_LABEL(caption), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(caption), 18);
    gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-bg-caption");
    gtk_box_pack_start(GTK_BOX(column), art, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(column), caption, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(child), column);
    g_object_set_data_full(G_OBJECT(child), "choice", g_strdup(choice), g_free);
    gtk_widget_set_tooltip_text(child, title);
    atk_object_set_name(gtk_widget_get_accessible(child), title);
    gtk_container_add(GTK_CONTAINER(e->grid), child);
}

static void fill_grid(Editor *e) {
    GList *old = gtk_container_get_children(GTK_CONTAINER(e->grid));
    for (GList *l = old; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(old);
    add_tile(e, FG_BACKGROUND_DEFAULT, STILLO_UBUNTU_THEME ? "Ubuntu" : "Stillo");
    add_tile(e, FG_BACKGROUND_SOLID, "Color only");
    g_autoptr(GPtrArray) found = list_pictures(e);
    for (guint i = 0; i < found->len; i++) {
        const char *path = g_ptr_array_index(found, i);
        g_autofree char *uri = g_filename_to_uri(path, NULL, NULL);
        g_autofree char *title = title_of(path);
        if (uri) add_tile(e, uri, title);
    }
    gtk_widget_show_all(e->grid);
}

/* ---- Add Picture… ---- */

static void picture_added(GtkNativeDialog *dialog, int response, Editor *e) {
    if (response == GTK_RESPONSE_ACCEPT) {
        g_autoptr(GFile) source = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog));
        g_autofree char *dir = added_dir();
        g_autofree char *base = source ? g_file_get_basename(source) : NULL;
        g_autoptr(GError) error = NULL;
        /* A picture the grid already offers is chosen as it is. */
        g_autofree char *picked = source ? g_file_get_path(source) : NULL;
        g_autofree char *picked_real = picked ? realpath(picked, NULL) : NULL;
        g_autoptr(GPtrArray) offered = list_pictures(e);
        for (guint i = 0; picked_real && i < offered->len; i++) {
            g_autofree char *real = realpath(g_ptr_array_index(offered, i), NULL);
            if (g_strcmp0(real, picked_real) == 0) {
                g_autofree char *uri = g_filename_to_uri(g_ptr_array_index(offered, i), NULL, NULL);
                choose(e, uri);
                g_clear_pointer(&base, g_free);
                break;
            }
        }
        g_autofree char *lower = base ? g_ascii_strdown(base, -1) : NULL;
        if (base && picked && g_str_has_suffix(lower, ".xml")) {
            /* A background description names its pictures by path, so it is used where it is. */
            g_autoptr(FgDynamic) set = fg_dynamic_load(picked, FALSE, &error);
            if (set) {
                g_autofree char *uri = g_filename_to_uri(picked, NULL, NULL);
                choose(e, uri);
                fill_grid(e);
            }
            g_clear_pointer(&base, g_free);
        }
        if (base && g_mkdir_with_parents(dir, 0700) == 0) {
            /* Keep a copy: a file picked through the portal or on removable media may go away. */
            g_autofree char *target = g_build_filename(dir, base, NULL);
            for (int n = 2; g_file_test(target, G_FILE_TEST_EXISTS) && n < 1000; n++) {
                g_free(target);
                g_autofree char *stem = g_strdup(base);
                char *dot = strrchr(stem, '.');
                const char *ext = dot ? strrchr(base, '.') : "";
                if (dot) *dot = '\0';
                g_autofree char *name = g_strdup_printf("%s-%d%s", stem, n, ext);
                target = g_build_filename(dir, name, NULL);
            }
            g_autoptr(GFile) copy = g_file_new_for_path(target);
            if (g_file_copy(source, copy, G_FILE_COPY_NONE, NULL, NULL, NULL, &error)) {
                g_autofree char *uri = g_file_get_uri(copy);
                fill_grid(e);
                choose(e, uri);
            }
        }
        if (error) {
            g_autofree char *message = g_strdup_printf("Could not add the picture: %s", error->message);
            fg_error(message);
        }
    }
    g_object_unref(dialog);
}

static void add_picture(GtkButton *button, Editor *e) {
    (void)button;
    GtkFileChooserNative *chooser = gtk_file_chooser_native_new("Add Picture", fg_settings_window,
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Add", "_Cancel");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Pictures");
    gtk_file_filter_add_pixbuf_formats(filter);
    gtk_file_filter_add_mime_type(filter, "image/heic");
    gtk_file_filter_add_mime_type(filter, "image/heif");
    gtk_file_filter_add_pattern(filter, "*.heic");
    gtk_file_filter_add_pattern(filter, "*.HEIC");
    gtk_file_filter_add_pattern(filter, "*.xml");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(chooser), filter);
    const char *pictures_dir = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    if (pictures_dir) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser), pictures_dir);
    g_signal_connect(chooser, "response", G_CALLBACK(picture_added), e);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(chooser));
}

/* ---- Keeping the controls in step with the settings ---- */

static const char *const fit_ids[] = {"fill", "fit", "center", "tile"};

static void show_all(GtkWidget *widget, gpointer data) {
    (void)data;
    gtk_widget_show_all(widget);
}

static void refresh(Editor *e) {
    e->updating = TRUE;
    FgFit fit = fg_background_fit(e->settings);
    for (int i = 0; i < 4; i++)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->fit_buttons[i]), (int)fit == i);
    GdkRGBA color;
    fg_background_color(e->settings, &color);
    gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(e->color), &color);
    /* The row is kept out of the page's show-all, so its own contents are shown here. */
    gboolean own = has_own_picture(e);
    if (own) gtk_container_foreach(GTK_CONTAINER(e->reset_row), show_all, NULL);
    gtk_widget_set_visible(e->reset_row, own);
    gtk_widget_set_visible(e->reset_line, own);
    /* The dynamic rows appear while either appearance of the edited display shows a dynamic set. */
    g_autofree char *light_choice = fg_background_choice(e->settings, e->connector, FALSE);
    g_autofree char *dark_choice = fg_background_choice(e->settings, e->connector, TRUE);
    gboolean dynamic = is_dynamic_set(e, light_choice) || is_dynamic_set(e, dark_choice);
    if (dynamic && !gtk_widget_get_visible(e->dynamic_section))
        gtk_container_foreach(GTK_CONTAINER(e->dynamic_section), show_all, NULL);
    gtk_widget_set_visible(e->dynamic_section, dynamic);
    FgDynamicPrefs prefs;
    fg_dynamic_prefs_read(e->settings, &prefs);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->mode_buttons[prefs.mode]), TRUE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->timing_buttons[prefs.timing]), TRUE);
    gboolean by_time = prefs.mode == FG_DYNAMIC_TIME;
    gtk_widget_set_sensitive(e->timing_row, by_time);
    gtk_widget_set_sensitive(e->place_row, by_time && prefs.timing == FG_DYNAMIC_SUN);
    gtk_widget_set_sensitive(e->sun_row, by_time && prefs.timing == FG_DYNAMIC_SUN);
    gtk_widget_set_sensitive(e->preview_row, by_time);
    if (!gtk_widget_has_focus(e->place)) {
        gtk_entry_set_text(GTK_ENTRY(e->place), prefs.automatic ? "" : prefs.place);
        g_autofree char *hint = prefs.automatic && prefs.place
            ? g_strdup_printf("%s (from the time zone)", prefs.place) : g_strdup("A city or coordinates");
        gtk_entry_set_placeholder_text(GTK_ENTRY(e->place), hint);
    }
    if (prefs.has_place) {
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        double rise, noon, set;
        gboolean polar_day;
        if (fg_sun_times(prefs.latitude, prefs.longitude, now, &rise, &noon, &set, &polar_day)) {
            int r = ((int)round(rise / 60) + 1440) % 1440, st = ((int)round(set / 60) + 1440) % 1440;
            g_autofree char *text = g_strdup_printf("\u2600 %02d:%02d   \u263E %02d:%02d", r / 60, r % 60, st / 60, st % 60);
            gtk_label_set_text(GTK_LABEL(e->sun_label), text);
        } else {
            gtk_label_set_text(GTK_LABEL(e->sun_label), polar_day ? "Midnight sun" : "Polar night");
        }
    } else {
        gtk_label_set_text(GTK_LABEL(e->sun_label), "Choose a place");
    }
    fg_dynamic_prefs_clear(&prefs);
    e->updating = FALSE;
    for (int i = 0; i < 2; i++) gtk_widget_queue_draw(e->previews[i]);
    gtk_widget_queue_draw(e->grid);
}

static void settings_changed(GSettings *settings, const char *key, Editor *e) {
    (void)settings; (void)key;
    refresh(e);
}

static void scheme_changed(GSettings *settings, const char *key, GtkWidget *card) {
    (void)settings; (void)key;
    refresh(g_object_get_data(G_OBJECT(card), "fg-background"));
}

static void fit_toggled(GtkToggleButton *button, Editor *e) {
    if (e->updating || !gtk_toggle_button_get_active(button)) return;
    g_settings_set_string(e->settings, "picture-options", g_object_get_data(G_OBJECT(button), "fit"));
}

static void variant_toggled(GtkToggleButton *button, Editor *e) {
    if (!gtk_toggle_button_get_active(button)) return;
    e->variant = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "variant"));
    refresh(e);
}

static void color_set(GtkColorButton *button, Editor *e) {
    if (e->updating) return;
    GdkRGBA color;
    gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button), &color);
    g_autofree char *text = g_strdup_printf("#%02x%02x%02x", (int)round(color.red * 255), (int)round(color.green * 255),
                                            (int)round(color.blue * 255));
    g_settings_set_string(e->settings, "primary-color", text);
}

static void display_changed(GtkComboBox *combo, Editor *e) {
    const char *id = gtk_combo_box_get_active_id(combo);
    g_free(e->connector);
    e->connector = id && *id ? g_strdup(id) : NULL;
    refresh(e);
}

static GtkWidget *segmented(Editor *e, const char *const *labels, int count, GtkWidget **buttons, const char *key,
                            GCallback toggled) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "linked");
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-segmented");
    GtkWidget *first = NULL;
    for (int i = 0; i < count; i++) {
        GtkWidget *b = first ? gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(first), labels[i])
                             : gtk_radio_button_new_with_label(NULL, labels[i]);
        if (!first) first = b;
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        if (key && !g_str_equal(key, "variant")) g_object_set_data(G_OBJECT(b), key, (gpointer)fit_ids[i]);
        else g_object_set_data(G_OBJECT(b), "variant", GINT_TO_POINTER(i));
        g_signal_connect(b, "toggled", toggled, e);
        gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
        if (buttons) buttons[i] = b;
    }
    return box;
}

static void screen_free(gpointer data) {
    Screen *s = data;
    g_free(s->connector);
    g_free(s->label);
    g_free(s);
}

static GPtrArray *read_screens(gboolean indexing) {
    GPtrArray *screens = g_ptr_array_new_with_free_func(screen_free);
    /* Ask the display server this window is on, whatever XDG_SESSION_TYPE says. */
    DisplayState *state = indexing ? NULL : display_read(GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()), NULL);
    for (guint i = 0; state && i < state->heads->len; i++) {
        DisplayHead *h = g_ptr_array_index(state->heads, i);
        if (!h->enabled) continue;
        Screen *s = g_new0(Screen, 1);
        s->connector = g_strdup(h->name);
        s->label = h->description && *h->description ? g_strdup_printf("%s (%s)", h->description, h->name)
                                                      : g_strdup(h->name);
        int w = 0, ht = 0;
        display_head_size(h, &w, &ht);
        s->scale = state->wayland && h->scale > 0 ? h->scale : 1;
        s->width = w > 0 ? w / s->scale : 1920;
        s->height = ht > 0 ? ht / s->scale : 1080;
        if (h->primary) g_ptr_array_insert(screens, 0, s);
        else g_ptr_array_add(screens, s);
    }
    if (state) display_free(state);
    return screens;
}

static void editor_free(gpointer data) {
    Editor *e = data;
    if (e->minute_timer) g_source_remove(e->minute_timer);
    g_clear_object(&e->settings);
    g_ptr_array_unref(e->screens);
    g_free(e->connector);
    g_free(e);
}

/* ---- The dynamic wallpaper rows ---- */

static void mode_toggled(GtkToggleButton *button, Editor *e) {
    if (e->updating || !gtk_toggle_button_get_active(button)) return;
    g_settings_set_string(e->settings, "dynamic-mode", g_object_get_data(G_OBJECT(button), "nick"));
}

static void timing_toggled(GtkToggleButton *button, Editor *e) {
    if (e->updating || !gtk_toggle_button_get_active(button)) return;
    g_settings_set_string(e->settings, "dynamic-timing", g_object_get_data(G_OBJECT(button), "nick"));
}

static GtkWidget *choice_buttons(Editor *e, const char *const *labels, const char *const *nicks, GtkWidget **buttons,
                                 GCallback toggled) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "linked");
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-segmented");
    for (int i = 0; i < 2; i++) {
        buttons[i] = i ? gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(buttons[0]), labels[i])
                       : gtk_radio_button_new_with_label(NULL, labels[i]);
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(buttons[i]), FALSE);
        g_object_set_data(G_OBJECT(buttons[i]), "nick", (gpointer)nicks[i]);
        g_signal_connect(buttons[i], "toggled", toggled, e);
        gtk_box_pack_start(GTK_BOX(box), buttons[i], FALSE, FALSE, 0);
    }
    return box;
}

static void set_place(Editor *e, const char *name, double latitude, double longitude) {
    (void)e;
    GSettings *batch = batch_begin();
    g_settings_set_string(batch, "sun-location", name);
    g_settings_set_double(batch, "sun-latitude", latitude);
    g_settings_set_double(batch, "sun-longitude", longitude);
    batch_end(batch);
}

/* A typed place: empty for the time zone's city, a city the time zone tables know, or coordinates. */
static void place_activated(GtkEntry *entry, Editor *e) {
    g_autofree char *text = g_strstrip(g_strdup(gtk_entry_get_text(entry)));
    GtkStyleContext *style = gtk_widget_get_style_context(GTK_WIDGET(entry));
    gtk_style_context_remove_class(style, "error");
    if (!*text) {
        g_autofree char *stored = g_settings_get_string(e->settings, "sun-location");
        if (*stored) set_place(e, "", 0, 0);
        return;
    }
    double lat, lon;
    if (fg_parse_coordinates(text, &lat, &lon)) {
        set_place(e, text, lat, lon);
        return;
    }
    const GPtrArray *places = fg_places();
    for (guint i = 0; i < places->len; i++) {
        const FgPlace *p = g_ptr_array_index(places, i);
        if (g_utf8_collate(p->name, text) == 0 || g_ascii_strcasecmp(p->name, text) == 0 ||
            g_ascii_strcasecmp(p->zone, text) == 0) {
            set_place(e, p->name, p->latitude, p->longitude);
            gtk_entry_set_text(entry, p->name);
            return;
        }
    }
    gtk_style_context_add_class(style, "error");
}

static gboolean place_left(GtkWidget *entry, GdkEvent *event, Editor *e) {
    (void)event;
    place_activated(GTK_ENTRY(entry), e);
    return FALSE;
}

static gboolean place_matched(GtkEntryCompletion *completion, GtkTreeModel *model, GtkTreeIter *iter, Editor *e) {
    (void)completion;
    g_autofree char *name = NULL;
    double lat = 0, lon = 0;
    gtk_tree_model_get(model, iter, 0, &name, 2, &lat, 3, &lon, -1);
    gtk_entry_set_text(GTK_ENTRY(e->place), name);
    set_place(e, name, lat, lon);
    return TRUE;
}

static gboolean place_matches(GtkEntryCompletion *completion, const char *key, GtkTreeIter *iter, gpointer data) {
    (void)data;
    GtkTreeModel *model = gtk_entry_completion_get_model(completion);
    g_autofree char *name = NULL, *zone = NULL;
    gtk_tree_model_get(model, iter, 0, &name, 1, &zone, -1);
    g_autofree char *n = g_utf8_casefold(name, -1), *z = g_utf8_casefold(zone, -1), *k = g_utf8_casefold(key, -1);
    return g_str_has_prefix(n, k) || strstr(z, k) != NULL;
}

static GtkWidget *place_entry(Editor *e) {
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 22);
    GtkListStore *store = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
    const GPtrArray *places = fg_places();
    for (guint i = 0; i < places->len; i++) {
        const FgPlace *p = g_ptr_array_index(places, i);
        gtk_list_store_insert_with_values(store, NULL, -1, 0, p->name, 1, p->zone, 2, p->latitude, 3, p->longitude, -1);
    }
    GtkEntryCompletion *completion = gtk_entry_completion_new();
    gtk_entry_completion_set_model(completion, GTK_TREE_MODEL(store));
    gtk_entry_completion_set_text_column(completion, 0);
    gtk_entry_completion_set_match_func(completion, place_matches, NULL, NULL);
    gtk_entry_completion_set_minimum_key_length(completion, 2);
    g_signal_connect(completion, "match-selected", G_CALLBACK(place_matched), e);
    gtk_entry_set_completion(GTK_ENTRY(entry), completion);
    g_object_unref(completion);
    g_object_unref(store);
    g_signal_connect(entry, "activate", G_CALLBACK(place_activated), e);
    g_signal_connect(entry, "focus-out-event", G_CALLBACK(place_left), e);
    return entry;
}

static char *preview_label(GtkScale *scale, double value, Editor *e) {
    (void)scale;
    if (e->preview_minutes < 0) return g_strdup("Now");
    int m = (int)value;
    return g_strdup_printf("%02d:%02d", m / 60, m % 60);
}

static void preview_moved(GtkRange *range, Editor *e) {
    if (e->updating) return;
    e->preview_minutes = (int)gtk_range_get_value(range);
    for (int i = 0; i < 2; i++) gtk_widget_queue_draw(e->previews[i]);
}

static void preview_now(GtkButton *button, Editor *e) {
    (void)button;
    e->preview_minutes = -1;
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    e->updating = TRUE;
    gtk_range_set_value(GTK_RANGE(e->preview_scale), g_date_time_get_hour(now) * 60 + g_date_time_get_minute(now));
    e->updating = FALSE;
    gtk_widget_queue_draw(e->preview_scale);
    for (int i = 0; i < 2; i++) gtk_widget_queue_draw(e->previews[i]);
}

/* Once a minute the previews and tiles follow the time of day. */
static gboolean minute_passed(gpointer data) {
    Editor *e = data;
    if (gtk_widget_get_visible(e->dynamic_section)) {
        if (e->preview_minutes < 0) preview_now(NULL, e);
        gtk_widget_queue_draw(e->grid);
    }
    return G_SOURCE_CONTINUE;
}

static GtkWidget *last_row(GtkWidget *card) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(card));
    GtkWidget *row = g_list_last(rows)->data;
    g_list_free(rows);
    return row;
}

static void dynamic_rows(Editor *e, GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Dynamic wallpaper");
    e->dynamic_section = gtk_widget_get_parent(card);
    static const char *const modes[] = {"Time of Day", "Light & Dark"}, *const mode_nicks[] = {"time", "appearance"};
    fg_row(card, "Changes with", "Shift through the pictures over the day, or show the day picture in the light "
           "appearance and the night picture in the dark one.",
           choice_buttons(e, modes, mode_nicks, e->mode_buttons, G_CALLBACK(mode_toggled)));
    static const char *const timings[] = {"Sunrise & Sunset", "Clock"}, *const timing_nicks[] = {"sun", "clock"};
    fg_row(card, "Timing", "Follow today's sunrise and sunset where you are, or the clock times the wallpaper was made with.",
           choice_buttons(e, timings, timing_nicks, e->timing_buttons, G_CALLBACK(timing_toggled)));
    e->timing_row = last_row(card);
    e->place = place_entry(e);
    fg_row(card, "Location", "A city or coordinates such as 48.2, 16.4. Leave it empty to use your time zone's city. "
           "Nothing is looked up online.", e->place);
    e->place_row = last_row(card);
    e->sun_label = gtk_label_new(NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->sun_label), "fg-detail");
    fg_row(card, "Sunrise and sunset", "Today, at this location.", e->sun_label);
    e->sun_row = last_row(card);
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    e->preview_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 24 * 60 - 1, 15);
    gtk_widget_set_size_request(e->preview_scale, 220, -1);
    gtk_scale_set_value_pos(GTK_SCALE(e->preview_scale), GTK_POS_LEFT);
    gtk_scale_add_mark(GTK_SCALE(e->preview_scale), 6 * 60, GTK_POS_BOTTOM, NULL);
    gtk_scale_add_mark(GTK_SCALE(e->preview_scale), 12 * 60, GTK_POS_BOTTOM, NULL);
    gtk_scale_add_mark(GTK_SCALE(e->preview_scale), 18 * 60, GTK_POS_BOTTOM, NULL);
    atk_object_set_name(gtk_widget_get_accessible(e->preview_scale), "Preview time of day");
    g_signal_connect(e->preview_scale, "format-value", G_CALLBACK(preview_label), e);
    g_signal_connect(e->preview_scale, "value-changed", G_CALLBACK(preview_moved), e);
    GtkWidget *now = gtk_button_new_with_label("Now");
    g_signal_connect(now, "clicked", G_CALLBACK(preview_now), e);
    gtk_box_pack_start(GTK_BOX(controls), e->preview_scale, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), now, FALSE, FALSE, 0);
    fg_row(card, "Preview", "Shows the pictures above at another time of day. The desktop keeps the real time.", controls);
    e->preview_row = last_row(card);
    gtk_widget_set_no_show_all(e->dynamic_section, TRUE);
    e->preview_minutes = -1;
    preview_now(NULL, e);
    e->minute_timer = g_timeout_add_seconds(60, minute_passed, e);
}

/* The two previews are also the appearance switch, as in macOS: choosing one turns the desktop light or dark. */
static void appearance_chosen(GtkButton *button, Editor *e) {
    gboolean dark = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "dark"));
    if (e->interface)
        g_settings_set_string(e->interface, "color-scheme", dark ? "prefer-dark" : "prefer-light");
}

static GtkWidget *preview(Editor *e, gboolean dark) {
    GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *art = gtk_drawing_area_new();
    gtk_widget_set_size_request(art, 236, 146);
    g_object_set_data(G_OBJECT(art), "dark", GINT_TO_POINTER(dark));
    g_signal_connect(art, "draw", G_CALLBACK(draw_preview), e);
    gtk_box_pack_start(GTK_BOX(column), art, FALSE, FALSE, 0);
    GtkWidget *caption = gtk_label_new(dark ? "Dark" : "Light");
    gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-bg-caption");
    gtk_box_pack_start(GTK_BOX(column), caption, FALSE, FALSE, 0);
    e->previews[dark] = art;
    if (!e->interface)
        return column;
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-bg-choice");
    gtk_container_add(GTK_CONTAINER(button), column);
    g_object_set_data(G_OBJECT(button), "dark", GINT_TO_POINTER(dark));
    atk_object_set_name(gtk_widget_get_accessible(button), dark ? "Dark appearance" : "Light appearance");
    gtk_widget_set_tooltip_text(button, dark ? "Use the dark appearance" : "Use the light appearance");
    g_signal_connect(button, "clicked", G_CALLBACK(appearance_chosen), e);
    return button;
}

void fg_background_section(GtkWidget *body, GSettings *interface, gboolean indexing) {
    GtkWidget *card = fg_group(body, "Background");
    GSettings *settings = fg_background_settings();
    if (!settings) {
        fg_row(card, "Background preferences unavailable", "Reinstall Stillo to restore its settings schemas.", NULL);
        return;
    }
    Editor *e = g_new0(Editor, 1);
    e->settings = settings;
    e->interface = interface;
    e->screens = read_screens(indexing);
    g_object_set_data_full(G_OBJECT(card), "fg-background", e, editor_free);
    e->card = card;
    /* The editor owns settings, so its handler goes with it; the shared interface settings outlive the page. */
    g_signal_connect(settings, "changed", G_CALLBACK(settings_changed), e);
    if (interface) g_signal_connect_object(interface, "changed::color-scheme", G_CALLBACK(scheme_changed), card, 0);

    GtkWidget *previews = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
    gtk_widget_set_halign(previews, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(previews), "fg-bg-previews");
    gtk_box_pack_start(GTK_BOX(previews), preview(e, FALSE), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(previews), preview(e, TRUE), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), previews, FALSE, FALSE, 0);

    GtkWidget *displays = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(displays), "", "All displays");
    for (guint i = 0; i < e->screens->len; i++) {
        Screen *s = g_ptr_array_index(e->screens, i);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(displays), s->connector, s->label);
    }
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(displays), "");
    g_signal_connect(displays, "changed", G_CALLBACK(display_changed), e);
    gtk_widget_set_sensitive(displays, e->screens->len > 1);
    fg_row(card, "Show on", e->screens->len > 1 ? "Give each display its own picture, or one for all."
                                                : "Connect another display to give it its own picture.", displays);

    static const char *const variants[] = {"Light & Dark", "Light", "Dark"};
    fg_row(card, "Use for", "A picture can differ between the light and dark appearance.",
           segmented(e, variants, 3, e->variant_buttons, "variant", G_CALLBACK(variant_toggled)));

    GtkWidget *add = gtk_button_new_with_label("Add Picture…");
    g_signal_connect(add, "clicked", G_CALLBACK(add_picture), e);
    fg_row(card, "Pictures", "From Stillo, the system, your Pictures/Wallpapers folder and pictures you add. "
           "Dynamic wallpapers (marked with a sun) change through the day, including macOS .heic ones.", add);

    e->grid = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(e->grid), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(e->grid), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(e->grid), 2);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(e->grid), 8);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(e->grid), 4);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(e->grid), 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->grid), "fg-bg-grid");
    g_signal_connect(e->grid, "child-activated", G_CALLBACK(tile_activated), e);
    gtk_box_pack_start(GTK_BOX(card), e->grid, FALSE, FALSE, 0);
    if (!indexing) fill_grid(e);

    GtkWidget *reset = gtk_button_new_with_label("Use Shared Picture");
    g_signal_connect(reset, "clicked", G_CALLBACK(reset_display), e);
    fg_row(card, "This display has its own picture", "The other displays keep theirs.", reset);
    e->reset_row = gtk_widget_get_parent(reset);
    GList *rows = gtk_container_get_children(GTK_CONTAINER(card));
    GList *at = g_list_find(rows, e->reset_row);
    e->reset_line = at && at->prev ? at->prev->data : gtk_label_new(NULL);
    g_list_free(rows);
    gtk_widget_set_no_show_all(e->reset_row, TRUE);
    gtk_widget_set_no_show_all(e->reset_line, TRUE);

    dynamic_rows(e, body);

    card = fg_group(body, "Picture position");
    static const char *const fits[] = {"Fill", "Fit", "Center", "Tile"};
    fg_row(card, "Position", "Fill covers the display and crops; Fit shows the whole picture.",
           segmented(e, fits, 4, e->fit_buttons, "fit", G_CALLBACK(fit_toggled)));
    e->color = gtk_color_button_new();
    gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(e->color), FALSE);
    gtk_color_button_set_title(GTK_COLOR_BUTTON(e->color), "Background Color");
    g_signal_connect(e->color, "color-set", G_CALLBACK(color_set), e);
    fg_row(card, "Background color", "Fills around a picture that doesn't cover the display, and Color only.", e->color);
    refresh(e);
}
