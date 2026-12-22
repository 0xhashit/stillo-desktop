/* Desktop widgets from plugins. A plugin that lists `desktop-widgets` in Provides= owns its plugin ID on the
 * session bus and exports org.stillo.DesktopWidgets1 at /org/stillo/DesktopWidgets:
 *   GetWidgets() -> a(sa{sv})   widget ID and its content (see data/examples/PLUGINS.md)
 *   Activate(s widget, s item)  a click on the widget ("") or on one of its items
 *   signal WidgetsChanged()
 * The shell draws every widget itself, in the desktop's own style, on the wallpaper window of a display:
 * frosted glass over the picture, behind every window. Widgets line up on a grid from a corner of the main
 * display; one dragged by hand keeps its display and cell (org.stillo.desktop.widgets positions). A card can be
 * dragged onto another display: while the pointer is over it, a stand-in card follows the pointer there. A widget
 * whose display is unplugged waits on the main display, near the same cell, and goes back when it returns. Dragging
 * a card's edge or corner resizes it like a window, to any whole number of grid cells (stored as "6x3"); while a card is moved or
 * resized, the free cells show faintly and a blue outline marks where it lands (show-grid). A plugin
 * that also has a top-bar item shows in the top bar, on the desktop or both (placement); the tray hides the
 * items of a plugin set to the desktop only. */
#include "../motion/animation.h"
#include "shell.h"
#include "../plugins/plugins.h"
#include <math.h>

#define SCHEMA "org.stillo.desktop.widgets"
#define DEADLINE_MS 1500
#define CELL 164   /* a small widget is one cell square */
#define GAP gap   /* the spacing setting: 8, 16 or 24 */
#define PITCH (CELL + GAP)
#define PAD 22     /* room around a card for its shadow */
#define RADIUS 22.0
#define EDGE 16    /* least space between the grid and the display's left and right edges */
#define BAR 36
#define DRAG_SLOP 6
#define EDGE_GRIP 10 /* how far inside a card's right or bottom edge a drag resizes it */

static int gap = 16;

/* Edges a card is resized by; the opposite edges stay where they are. */
enum { RESIZE_RIGHT = 1, RESIZE_BOTTOM = 2, RESIZE_LEFT = 4, RESIZE_TOP = 8 };

typedef struct {
    char *key, *plugin, *id;
    GVariant *content; /* a{sv} */
} Widget;

typedef struct Layer Layer;
typedef struct {
    Layer *layer;
    char *key;
    GtkWidget *area;
    int x, y;            /* top-left of the card (not the shadow) in the layer */
    int cols, rows;
    /* Moving: by the user's drag, or gliding into its cell. */
    gboolean pressed, dragging;
    gboolean away;       /* dragged onto another display: the stand-in there is drawn, this one is not */
    int resizing;        /* RESIZE_* edges the pointer holds, from the press */
    gboolean sizing;     /* the pointer has moved far enough to resize */
    int edge;            /* the edges under the pointer, for the cursor */
    int start_x, start_y, start_w, start_h; /* the card when the resize began */
    double press_x, press_y;
    int grab_x, grab_y;  /* where the pointer holds the card, from its top-left */
    int from_x, from_y, to_x, to_y;
    guint glide_tick;
    int hover;           /* the item under the pointer, or -1 */
    GArray *item_boxes;  /* left, top, right and bottom of each drawn item, in card coordinates */
    GPtrArray *item_ids; /* the ID of each drawn item, in the same order */
} Card;

struct Layer {
    GdkMonitor *monitor;
    GtkWidget *window, *fixed;
    GHashTable *cards; /* key -> Card */
    /* While a card on this display is moved or resized: where it will land, in layer coordinates. */
    gboolean guide;
    GdkRectangle target;
};

static GDBusConnection *bus;
static GSettings *settings;
static GHashTable *widgets;   /* provider -> GPtrArray of Widget */
static GHashTable *owners;    /* provider -> its unique bus name */
static GHashTable *fetching;  /* provider -> GCancellable */
static GPtrArray *layers;
static gboolean ready;
/* A drag onto another display: the card the pointer pressed keeps the pointer, and the stand-in on the display
 * under the pointer shows where it goes. */
static Card *drag_source, *drag_ghost;

/* ---- Settings ---- */

static gboolean has_key(const char *key) {
    if (!settings) return FALSE;
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(settings, "settings-schema", &schema, NULL);
    return g_settings_schema_has_key(schema, key);
}

static char *placement_of(const char *plugin) {
    if (!fg_plugins_offers(plugin, "top-bar")) return g_strdup("desktop");
    const char *chosen = NULL;
    g_autoptr(GVariant) map = has_key("placement") ? g_settings_get_value(settings, "placement") : NULL;
    if (map && g_variant_lookup(map, plugin, "&s", &chosen) &&
        (g_str_equal(chosen, "desktop") || g_str_equal(chosen, "both") || g_str_equal(chosen, "top-bar")))
        return g_strdup(chosen);
    return g_strdup("top-bar");
}

static gboolean locked(void);

gboolean fg_desktop_widgets_locked(void) {
    return locked();
}

void fg_desktop_widgets_set_locked(gboolean lock) {
    if (has_key("locked")) g_settings_set_boolean(settings, "locked", lock);
}

gboolean fg_desktop_widgets_hides_top_bar(const char *plugin) {
    if (!plugin || !settings || !fg_plugins_offers(plugin, "desktop-widgets")) return FALSE;
    g_autofree char *where = placement_of(plugin);
    return g_str_equal(where, "desktop");
}

static gboolean shown_on_desktop(const Widget *w) {
    if (!settings || !g_settings_get_boolean(settings, "show-widgets")) return FALSE;
    g_autofree char *where = placement_of(w->plugin);
    if (g_str_equal(where, "top-bar")) return FALSE;
    g_auto(GStrv) hidden = g_settings_get_strv(settings, "hidden");
    return !g_strv_contains((const char *const *)hidden, w->key);
}

static const char *content_string(const Widget *w, const char *key, const char *fallback) {
    const char *value = NULL;
    if (w && w->content && g_variant_lookup(w->content, key, "&s", &value) && value) return value;
    return fallback;
}

/* Sizes in grid cells. A wide widget is twice the width of a medium or large one. */
static const struct { const char *name, *label; int cols, rows; } SIZES[] = {
    {"small", "Small", 1, 1},           {"medium", "Medium", 2, 1}, {"large", "Large", 2, 2},
    {"wide", "Wide", 4, 1},             {"extra-large", "Extra Large", 4, 2},
};

static gboolean locked(void) {
    return settings && has_key("locked") && g_settings_get_boolean(settings, "locked");
}

#define MAX_CELLS 12

/* A size the user dragged to: "COLSxROWS" in grid cells, such as "6x3". */
static gboolean custom_cells(const char *size, int *cols, int *rows) {
    int c = 0, r = 0;
    char end = 0;
    if (!size || sscanf(size, "%dx%d%c", &c, &r, &end) != 2) return FALSE;
    if (c < 1 || r < 1 || c > MAX_CELLS || r > MAX_CELLS) return FALSE;
    if (cols) *cols = c;
    if (rows) *rows = r;
    return TRUE;
}

static gboolean supports_size(const Widget *w, const char *size) {
    if (custom_cells(size, NULL, NULL)) return TRUE; /* any widget can be dragged to any size on the grid */
    g_autoptr(GVariant) sizes = w->content ? g_variant_lookup_value(w->content, "sizes", G_VARIANT_TYPE("as")) : NULL;
    if (!sizes || !g_variant_n_children(sizes)) return g_str_equal(content_string(w, "size", "small"), size);
    g_autofree const char **list = g_variant_get_strv(sizes, NULL);
    return g_strv_contains(list, size);
}

static const char *size_of(const Widget *w) {
    const char *chosen = NULL;
    g_autoptr(GVariant) map = g_settings_get_value(settings, "sizes");
    if (g_variant_lookup(map, w->key, "&s", &chosen) && supports_size(w, chosen)) {
        static char kept[16];
        g_strlcpy(kept, chosen, sizeof kept);
        return kept;
    }
    const char *size = content_string(w, "size", "small");
    for (guint i = 0; i < G_N_ELEMENTS(SIZES); i++)
        if (g_str_equal(size, SIZES[i].name)) return SIZES[i].name;
    return "small";
}

static void cells_of(const char *size, int *cols, int *rows) {
    *cols = *rows = 1;
    if (custom_cells(size, cols, rows)) return;
    for (guint i = 0; i < G_N_ELEMENTS(SIZES); i++)
        if (g_str_equal(size, SIZES[i].name)) {
            *cols = SIZES[i].cols;
            *rows = SIZES[i].rows;
        }
}

/* ---- The grid of a display ---- */

typedef struct {
    int origin_x, origin_y, cols, rows;
    gboolean right, bottom;
    guint8 *taken;
} Grid;

static void grid_init(Grid *g, Layer *layer) {
    GdkRectangle area;
    gdk_monitor_get_geometry(layer->monitor, &area);
    int corner = g_settings_get_enum(settings, "corner");
    g->right = corner == 0 || corner == 2;
    g->bottom = corner == 2 || corner == 3;
    int top = BAR + 20, bottom = area.height - MAX(fg_dock_bottom_space(layer->monitor), 0) - 20;
    int left = EDGE, right = area.width - EDGE;
    g->cols = MAX(0, (right - left + GAP) / PITCH);
    g->rows = MAX(0, (bottom - top + GAP) / PITCH);
    /* Columns that don't fill the width leave up to a cell spare. Split it between both sides, so neither edge
     * keeps a wide strip no card can reach. */
    g->origin_x = left + MAX(0, right - left - (g->cols * PITCH - GAP)) / 2;
    g->origin_y = g->bottom ? bottom - (g->rows * PITCH - GAP) : top;
    g->taken = g_new0(guint8, MAX(1, g->cols * g->rows));
}

/* Cells are counted from the corner, so widgets stay near it when the display changes size. */
static gboolean grid_fits(Grid *g, int c, int r, int w, int h) {
    if (c < 0 || r < 0 || c + w > g->cols || r + h > g->rows) return FALSE;
    for (int y = r; y < r + h; y++)
        for (int x = c; x < c + w; x++)
            if (g->taken[y * g->cols + x]) return FALSE;
    return TRUE;
}

static void grid_take(Grid *g, int c, int r, int w, int h, guint8 value) {
    for (int y = r; y < r + h; y++)
        for (int x = c; x < c + w; x++) g->taken[y * g->cols + x] = value;
}

static void grid_place(Grid *g, int c, int r, int w, int h, int *x, int *y) {
    int col = g->right ? g->cols - c - w : c;
    int row = g->bottom ? g->rows - r - h : r;
    *x = g->origin_x + col * PITCH;
    *y = g->origin_y + row * PITCH;
}

/* The corner-relative cell nearest a card whose top-left is at x, y. */
static void grid_cell_at(Grid *g, int x, int y, int w, int h, int *c, int *r) {
    int col = (int)lround((double)(x - g->origin_x) / PITCH), row = (int)lround((double)(y - g->origin_y) / PITCH);
    col = CLAMP(col, 0, MAX(0, g->cols - w));
    row = CLAMP(row, 0, MAX(0, g->rows - h));
    *c = g->right ? g->cols - col - w : col;
    *r = g->bottom ? g->rows - row - h : row;
}

/* Fills two-cell-wide bands from the corner: down the band, then the next band inwards, as on macOS. A wide
 * widget spans two bands. */
static gboolean grid_auto(Grid *g, int w, int h, int *c, int *r) {
    for (int band = 0; band * 2 < g->cols; band++)
        for (int row = 0; row < g->rows; row++)
            for (int col = band * 2; col < band * 2 + 2; col++)
                if (col + w <= band * 2 + MAX(2, w) && grid_fits(g, col, row, w, h)) {
                    *c = col; *r = row;
                    return TRUE;
                }
    for (int row = 0; row < g->rows; row++)
        for (int col = 0; col < g->cols; col++)
            if (grid_fits(g, col, row, w, h)) { *c = col; *r = row; return TRUE; }
    return FALSE;
}

static gboolean grid_nearest(Grid *g, int c0, int r0, int w, int h, int *c, int *r) {
    int best = -1;
    for (int row = 0; row < g->rows; row++)
        for (int col = 0; col < g->cols; col++) {
            if (!grid_fits(g, col, row, w, h)) continue;
            int d = (col - c0) * (col - c0) + (row - r0) * (row - r0);
            if (best < 0 || d < best) { best = d; *c = col; *r = row; }
        }
    return best >= 0;
}

/* ---- Colours and type ---- */

typedef struct { double r, g, b; } Rgb;

static Rgb tint_color(const char *tint, gboolean light) {
    static const struct { const char *name; Rgb dark, light; } tints[] = {
        {"blue", {0.04, 0.52, 1.00}, {0.00, 0.48, 1.00}},   {"indigo", {0.37, 0.36, 0.90}, {0.35, 0.34, 0.84}},
        {"purple", {0.75, 0.35, 0.95}, {0.69, 0.32, 0.87}}, {"pink", {1.00, 0.22, 0.37}, {1.00, 0.18, 0.33}},
        {"red", {1.00, 0.27, 0.23}, {1.00, 0.23, 0.19}},    {"orange", {1.00, 0.62, 0.04}, {1.00, 0.58, 0.00}},
        {"yellow", {1.00, 0.84, 0.04}, {0.90, 0.68, 0.00}}, {"green", {0.19, 0.82, 0.35}, {0.20, 0.78, 0.35}},
        {"teal", {0.25, 0.78, 0.88}, {0.19, 0.69, 0.78}},   {"graphite", {0.60, 0.60, 0.63}, {0.39, 0.39, 0.40}},
    };
    for (size_t i = 0; tint && i < G_N_ELEMENTS(tints); i++)
        if (g_str_equal(tint, tints[i].name)) return light ? tints[i].light : tints[i].dark;
    return light ? tints[0].light : tints[0].dark;
}

typedef struct {
    gboolean light;
    Rgb ink, accent;
    double muted; /* alpha of secondary text */
} Look;

static void set_ink(cairo_t *cr, const Look *look, double alpha) {
    cairo_set_source_rgba(cr, look->ink.r, look->ink.g, look->ink.b, alpha);
}

static PangoLayout *text(GtkWidget *widget, const char *words, double size, int weight) {
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, words);
    PangoFontDescription *font = pango_font_description_copy(
        pango_context_get_font_description(gtk_widget_get_pango_context(widget)));
    pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
    pango_font_description_set_weight(font, weight);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    /* Inter's tabular figures keep changing numbers from shifting sideways. */
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum 1"));
    pango_layout_set_attributes(layout, attrs);
    pango_attr_list_unref(attrs);
    return layout;
}

static int show_text(cairo_t *cr, GtkWidget *widget, const char *words, double size, int weight, double x, double y,
                     double width, int lines, PangoAlignment align) {
    PangoLayout *layout = text(widget, words, size, weight);
    pango_layout_set_width(layout, (int)(MAX(1, width) * PANGO_SCALE));
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(layout, align);
    if (lines > 1) {
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_height(layout, -lines);
    } else pango_layout_set_height(layout, 0);
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    return h;
}

static void show_icon(cairo_t *cr, GtkWidget *widget, const char *name, double x, double y, int size, Rgb color,
                      double alpha) {
    if (!name || !*name) return;
    GtkIconTheme *theme = gtk_icon_theme_get_for_screen(gtk_widget_get_screen(widget));
    int scale = gtk_widget_get_scale_factor(widget);
    g_autoptr(GtkIconInfo) info = gtk_icon_theme_lookup_icon_for_scale(theme, name, size, scale, GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!info) return;
    GdkRGBA fg = {color.r, color.g, color.b, 1};
    g_autoptr(GdkPixbuf) pixbuf = gtk_icon_info_is_symbolic(info)
        ? gtk_icon_info_load_symbolic(info, &fg, NULL, NULL, NULL, NULL, NULL)
        : gtk_icon_info_load_icon(info, NULL);
    if (!pixbuf) return;
    cairo_surface_t *surface = gdk_cairo_surface_create_from_pixbuf(pixbuf, scale, NULL);
    cairo_set_source_surface(cr, surface, x, y);
    cairo_paint_with_alpha(cr, alpha);
    cairo_surface_destroy(surface);
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

/* A soft shadow under a card of this size, blurred once and kept. */
static void box_blur_alpha(guint8 *px, int w, int h, int stride, int radius) {
    guint8 *line = g_malloc(MAX(w, h));
    int span = 2 * radius + 1;
    for (int pass = 0; pass < 3; pass++)
        for (int dir = 0; dir < 2; dir++) {
            int lines = dir ? w : h, len = dir ? h : w;
            for (int l = 0; l < lines; l++) {
                for (int i = 0; i < len; i++) line[i] = dir ? px[i * stride + l] : px[l * stride + i];
                int sum = 0;
                if (len <= 0) continue;
                for (int i = -radius; i <= radius; i++) sum += line[CLAMP(i, 0, len - 1)];
                for (int i = 0; i < len; i++) {
                    guint8 v = (guint8)((sum + span / 2) / span);
                    if (dir) px[i * stride + l] = v; else px[l * stride + i] = v;
                    sum += line[CLAMP(i + radius + 1, 0, len - 1)] - line[CLAMP(i - radius, 0, len - 1)];
                }
            }
        }
    g_free(line);
}

static cairo_surface_t *shadow_for(int w, int h) {
    static GHashTable *cache;
    if (!cache) cache = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)cairo_surface_destroy);
    gpointer key = GINT_TO_POINTER(w * 4096 + h);
    cairo_surface_t *s = g_hash_table_lookup(cache, key);
    if (s) return s;
    s = cairo_image_surface_create(CAIRO_FORMAT_A8, w + 2 * PAD, h + 2 * PAD);
    cairo_t *cr = cairo_create(s);
    rounded(cr, PAD + 2, PAD + 6, w - 4, h - 4, RADIUS);
    cairo_set_source_rgba(cr, 0, 0, 0, 1);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_flush(s);
    box_blur_alpha(cairo_image_surface_get_data(s), w + 2 * PAD, h + 2 * PAD, cairo_image_surface_get_stride(s), 6);
    cairo_surface_mark_dirty(s);
    g_hash_table_insert(cache, key, s);
    return s;
}

/* ---- Drawing a widget ---- */

static Widget *widget_by_key(const char *key) {
    if (!widgets || !key) return NULL;
    GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, widgets);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        GPtrArray *list = value;
        for (guint n = 0; n < list->len; n++) {
            Widget *w = g_ptr_array_index(list, n);
            if (g_str_equal(w->key, key)) return w;
        }
    }
    return NULL;
}

static void draw_ring(cairo_t *cr, GtkWidget *area, const Look *look, double cx, double cy, double radius,
                      double stroke, double fraction, const char *value, double text_size) {
    cairo_set_line_width(cr, stroke);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (fraction >= 0) {
        set_ink(cr, look, look->light ? 0.10 : 0.14);
        cairo_new_path(cr);
        cairo_arc(cr, cx, cy, radius, 0, 2 * G_PI);
        cairo_stroke(cr);
        double f = CLAMP(fraction, 0, 1);
        if (f > 0.004) {
            cairo_set_source_rgb(cr, look->accent.r, look->accent.g, look->accent.b);
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, radius, -G_PI / 2, -G_PI / 2 + f * 2 * G_PI);
            cairo_stroke(cr);
        }
    } else {
        set_ink(cr, look, look->light ? 0.06 : 0.09);
        cairo_new_path(cr);
        cairo_arc(cr, cx, cy, radius + stroke / 2, 0, 2 * G_PI);
        cairo_fill(cr);
    }
    set_ink(cr, look, 1);
    PangoLayout *layout = text(area, value, text_size, 600);
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    if (w > 2 * radius - stroke) { /* long values, such as a network rate, get smaller */
        g_object_unref(layout);
        layout = text(area, value, text_size * 0.78, 600);
        pango_layout_get_pixel_size(layout, &w, &h);
    }
    cairo_move_to(cr, cx - w / 2.0, cy - h / 2.0);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

static double gauge_row_height(double ring) {
    return ring > 40 ? ring + 21 : ring + 18;
}

/* Gauges in a grid of `per_row` columns. Returns the height used. */
static double draw_gauges(cairo_t *cr, GtkWidget *area, const Look *look, GVariant *gauges, guint first, guint count,
                          double x, double y, double width, int per_row, double ring) {
    guint across = MIN(count, (guint)per_row);
    double cell = MIN(width / per_row, ring + 40), stroke = ring > 50 ? 6 : ring > 40 ? 5 : 4;
    double row_h = gauge_row_height(ring);
    x += (width - cell * across) / 2;
    for (guint i = 0; i < count; i++) {
        const char *label, *value;
        double fraction;
        g_variant_get_child(gauges, first + i, "(&s&sd)", &label, &value, &fraction);
        double cx = x + cell * (i % per_row) + cell / 2, top = y + row_h * (i / per_row);
        draw_ring(cr, area, look, cx, top + ring / 2, ring / 2 - stroke / 2, stroke, fraction, value,
                  ring > 50 ? 13 : ring > 40 ? 11.5 : 10.5);
        set_ink(cr, look, look->muted);
        show_text(cr, area, label, ring > 40 ? 11 : 10, 500, cx - cell / 2 + 2, top + ring + (ring > 40 ? 5 : 3), cell - 4, 1,
                  PANGO_ALIGN_CENTER);
    }
    guint lines = (count + per_row - 1) / per_row;
    return lines * row_h + (lines > 1 ? 0 : 0);
}

static void draw_chart(cairo_t *cr, const Look *look, GVariant *chart, double x, double y, double w, double h) {
    gsize n = g_variant_n_children(chart);
    if (n < 2) return;
    const double *values = g_variant_get_fixed_array(chart, &n, sizeof(double));
    rounded(cr, x, y, w, h, 10);
    set_ink(cr, look, look->light ? 0.04 : 0.06);
    cairo_fill(cr);
    cairo_save(cr);
    rounded(cr, x, y, w, h, 10);
    cairo_clip(cr);
    double step = w / (n - 1), top = y + 6, span = h - 8;
    cairo_new_path(cr);
    for (gsize i = 0; i < n; i++) {
        double px = x + i * step, py = top + span * (1 - CLAMP(values[i], 0, 1));
        if (i == 0) cairo_move_to(cr, px, py);
        else {
            /* A gentle curve through the samples. */
            double prev_x = x + (i - 1) * step, prev_y = top + span * (1 - CLAMP(values[i - 1], 0, 1));
            cairo_curve_to(cr, prev_x + step / 2, prev_y, px - step / 2, py, px, py);
        }
    }
    cairo_path_t *line = cairo_copy_path(cr);
    cairo_line_to(cr, x + w, y + h);
    cairo_line_to(cr, x, y + h);
    cairo_close_path(cr);
    cairo_pattern_t *fill = cairo_pattern_create_linear(0, y, 0, y + h);
    cairo_pattern_add_color_stop_rgba(fill, 0, look->accent.r, look->accent.g, look->accent.b, 0.38);
    cairo_pattern_add_color_stop_rgba(fill, 1, look->accent.r, look->accent.g, look->accent.b, 0.02);
    cairo_set_source(cr, fill);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);
    cairo_new_path(cr);
    cairo_append_path(cr, line);
    cairo_path_destroy(line);
    cairo_set_source_rgb(cr, look->accent.r, look->accent.g, look->accent.b);
    cairo_set_line_width(cr, 2);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
    cairo_restore(cr);
}

/* Rows with an ID in row-ids are clickable, like items. */
static double draw_rows(cairo_t *cr, GtkWidget *area, Card *card, const Look *look, GVariant *rows, GVariant *ids,
                        double x, double y, double w, double room) {
    double used = 0, line = 22;
    for (gsize i = 0; i < g_variant_n_children(rows) && used + line <= room + 0.5; i++) {
        const char *icon, *label, *value, *id = "";
        g_variant_get_child(rows, i, "(&s&s&s)", &icon, &label, &value);
        if (ids && i < g_variant_n_children(ids)) g_variant_get_child(ids, i, "&s", &id);
        if (*id) {
            double top = y + used, bounds[4] = {x - 8, top - 1, x + w + 8, top + line - 1};
            if (card->hover == (int)card->item_ids->len) {
                rounded(cr, bounds[0], bounds[1], bounds[2] - bounds[0], bounds[3] - bounds[1], 8);
                set_ink(cr, look, look->light ? 0.07 : 0.10);
                cairo_fill(cr);
            }
            g_array_append_vals(card->item_boxes, bounds, 4);
            g_ptr_array_add(card->item_ids, g_strdup(id));
        }
        double lx = x;
        if (*icon) {
            Rgb muted = look->ink;
            show_icon(cr, area, icon, x, y + used + 3, 14, muted, look->muted);
            lx += 20;
        }
        /* The value keeps its full width; the label gets what is left, or gives way in a narrow widget. */
        PangoLayout *probe = text(area, value, 13, 600);
        int vw, vh;
        pango_layout_get_pixel_size(probe, &vw, &vh);
        g_object_unref(probe);
        double room_for_label = x + w - vw - 10 - lx;
        if (room_for_label >= 40) {
            set_ink(cr, look, look->muted);
            show_text(cr, area, label, 13, 500, lx, y + used + 2, room_for_label, 1, PANGO_ALIGN_LEFT);
            set_ink(cr, look, 1);
            show_text(cr, area, value, 13, 600, x + w - vw - 1, y + used + 2, vw + 1, 1, PANGO_ALIGN_RIGHT);
        } else {
            set_ink(cr, look, 1);
            show_text(cr, area, value, 12, 600, lx, y + used + 2, x + w - lx, 1, PANGO_ALIGN_RIGHT);
        }
        used += line;
    }
    return used;
}

static double draw_items(cairo_t *cr, GtkWidget *area, Card *card, const Look *look, GVariant *items, double x,
                         double y, double w, double room, int lines) {
    double used = 0;
    for (gsize i = 0; i < g_variant_n_children(items); i++) {
        const char *id, *title, *detail;
        g_variant_get_child(items, i, "(&s&s&s)", &id, &title, &detail);
        PangoLayout *probe = text(area, title, 13, 600);
        pango_layout_set_width(probe, (int)(w * PANGO_SCALE));
        pango_layout_set_wrap(probe, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_ellipsize(probe, PANGO_ELLIPSIZE_END);
        pango_layout_set_height(probe, -lines);
        int tw, th;
        pango_layout_get_pixel_size(probe, &tw, &th);
        g_object_unref(probe);
        double height = th + (*detail ? 16 : 0);
        if (used + height > room + 0.5) {
            if (used == 0 && room >= 18) height = room; /* one line at least */
            else break;
        }
        double top = y + used;
        if (card->hover == (int)card->item_ids->len) {
            rounded(cr, x - 8, top - 4, w + 16, height + 8, 10);
            set_ink(cr, look, look->light ? 0.07 : 0.10);
            cairo_fill(cr);
        }
        set_ink(cr, look, 1);
        show_text(cr, area, title, 13, 600, x, top, w, lines, PANGO_ALIGN_LEFT);
        if (*detail) {
            set_ink(cr, look, look->muted);
            show_text(cr, area, detail, 11, 500, x, top + th + 1, w, 1, PANGO_ALIGN_LEFT);
        }
        double bounds[4] = {x - 8, top - 4, x + w + 8, top + height + 4};
        g_array_append_vals(card->item_boxes, bounds, 4);
        g_ptr_array_add(card->item_ids, g_strdup(id));
        used += height + 10;
    }
    return used;
}

/* A titled group of items, such as "Review requests", with an optional badge such as a count. */
static double draw_section(cairo_t *cr, GtkWidget *area, Card *card, const Look *look, GVariant *section, double x,
                           double y, double w, double room) {
    const char *title, *badge;
    g_autoptr(GVariant) items = NULL;
    g_variant_get(section, "(&s&s@a(sss))", &title, &badge, &items);
    if (room < 34) return 0;
    double bw = 0;
    if (*badge) {
        PangoLayout *probe = text(area, badge, 11, 650);
        int tw, th;
        pango_layout_get_pixel_size(probe, &tw, &th);
        g_object_unref(probe);
        bw = MAX(tw + 12, 20);
        rounded(cr, x + w - bw, y, bw, 17, 8.5);
        cairo_set_source_rgba(cr, look->accent.r, look->accent.g, look->accent.b, look->light ? 0.16 : 0.26);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, look->accent.r, look->accent.g, look->accent.b);
        show_text(cr, area, badge, 11, 650, x + w - bw, y + 1, bw, 1, PANGO_ALIGN_CENTER);
        bw += 8;
    }
    set_ink(cr, look, look->muted);
    show_text(cr, area, title, 11.5, 650, x, y + 1, w - bw, 1, PANGO_ALIGN_LEFT);
    double used = 24;
    if (!g_variant_n_children(items)) {
        set_ink(cr, look, look->muted * 0.75);
        show_text(cr, area, "Nothing here", 12, 500, x, y + used, w, 1, PANGO_ALIGN_LEFT);
        return used + 26;
    }
    used += draw_items(cr, area, card, look, items, x, y + used, w, room - used, 1);
    return used + 6;
}

/* Items, then sections: side by side in columns where the widget is wide enough, otherwise one under another. */
static void draw_list(cairo_t *cr, GtkWidget *area, Card *card, const Look *look, GVariant *items, GVariant *sections,
                      double x, double y, double w, double bottom) {
    if (items && g_variant_n_children(items) && bottom - y >= 18)
        y += draw_items(cr, area, card, look, items, x, y, w, bottom - y, card->rows > 1 && !sections ? 2 : 1);
    gsize n = sections ? g_variant_n_children(sections) : 0;
    if (!n || bottom - y < 34) return;
    const double min_w = 190, gap = 22;
    guint columns = (guint)CLAMP((w + gap) / (min_w + gap), 1, n);
    double col_w = (w - gap * (columns - 1)) / columns;
    for (guint c = 0; c < columns; c++) {
        double cx = x + c * (col_w + gap), cy = y;
        if (c > 0) {
            cairo_rectangle(cr, cx - gap / 2 - 0.5, y + 2, 1, bottom - y - 4);
            set_ink(cr, look, look->light ? 0.08 : 0.10);
            cairo_fill(cr);
        }
        for (gsize i = c; i < n; i += columns) {
            g_autoptr(GVariant) section = g_variant_get_child_value(sections, i);
            double used = draw_section(cr, area, card, look, section, cx, cy, col_w, bottom - cy);
            if (used <= 0) break;
            cy += used + 4;
        }
    }
}

/* What a widget shows above or beside its list: headline, caption, gauges, chart and rows. */
static gboolean has_lead(const Widget *w) {
    static const char *const keys[] = {"headline", "caption", "gauges", "rows", "chart"};
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
        g_autoptr(GVariant) value = g_variant_lookup_value(w->content, keys[i], NULL);
        if (!value) continue;
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) ? *g_variant_get_string(value, NULL)
                                                                : g_variant_n_children(value) > 0)
            return TRUE;
    }
    return FALSE;
}

static void draw_body(cairo_t *cr, GtkWidget *area, Card *card, const Look *look, Widget *w, double x, double y,
                      double cw, double bottom, GVariant *items, GVariant *sections) {
    g_autoptr(GVariant) gauges = g_variant_lookup_value(w->content, "gauges", G_VARIANT_TYPE("a(ssd)"));
    g_autoptr(GVariant) rows = g_variant_lookup_value(w->content, "rows", G_VARIANT_TYPE("a(sss)"));
    g_autoptr(GVariant) row_ids = g_variant_lookup_value(w->content, "row-ids", G_VARIANT_TYPE("as"));
    g_autoptr(GVariant) chart = g_variant_lookup_value(w->content, "chart", G_VARIANT_TYPE("ad"));
    const char *headline = content_string(w, "headline", ""), *caption = content_string(w, "caption", "");
    const char *headline_icon = content_string(w, "headline-icon", "");
    gboolean small = card->cols == 1, large = card->rows >= 2;
    gsize n_gauges = gauges ? g_variant_n_children(gauges) : 0;
    gsize n_rows = rows ? g_variant_n_children(rows) : 0;
    gboolean list = items || sections;

    double left_w = cw;
    double side_x = x, side_y = y;
    gboolean beside = !small && !large && cw > 260 && *headline && (n_rows || list);
    if (*headline) {
        if (beside) left_w = cw * (cw > 400 ? 0.34 : 0.44);
        double size = small ? 34 : 40;
        if (*headline_icon) {
            show_icon(cr, area, headline_icon, x + left_w - (small ? 30 : 36), y + 4, small ? 28 : 34, look->ink, 1);
        }
        set_ink(cr, look, 1);
        int h = show_text(cr, area, headline, size, 500, x - 1, y - 4, left_w - (*headline_icon ? 36 : 0), 1, PANGO_ALIGN_LEFT);
        double cy = y - 4 + h - 4;
        if (*caption) {
            set_ink(cr, look, 1);
            cy += show_text(cr, area, caption, 13, 600, x, cy, left_w, small ? 2 : 2, PANGO_ALIGN_LEFT) + 2;
        }
        if (beside) {
            side_x = x + left_w + 14;
            cw -= left_w + 14;
        } else y = cy + 8;
    } else if (*caption) {
        set_ink(cr, look, 1);
        y += show_text(cr, area, caption, 13, 600, x, y, cw, 2, PANGO_ALIGN_LEFT) + 8;
    }
    if (beside) {
        double room = bottom - side_y;
        if (n_rows) side_y += draw_rows(cr, area, card, look, rows, row_ids, side_x, side_y, cw, room) + 6;
        if (list && bottom - side_y > 16) draw_list(cr, area, card, look, items, sections, side_x, side_y, cw, bottom);
        return;
    }

    if (n_gauges) {
        int per_row = small ? 2 : cw > 500 ? 8 : 4;
        guint max = small ? 4 : (guint)per_row * (guint)MIN(card->rows, 4);
        double ring = small ? (n_gauges > 2 ? 36 : 46) : !large && n_rows ? 52 : 58;
        guint count = MIN(n_gauges, max);
        if (!small && count < (guint)per_row) per_row = MAX(2, (int)count);
        double need = ((count + per_row - 1) / per_row) * gauge_row_height(ring);
        while (count > (guint)per_row && y + need > bottom + 3) { /* fewer lines when space runs out */
            count -= per_row;
            need = ((count + per_row - 1) / per_row) * gauge_row_height(ring);
        }
        if (small && n_gauges == 1) { /* one big ring fills a small widget */
            const char *label, *value;
            double fraction;
            g_variant_get_child(gauges, 0, "(&s&sd)", &label, &value, &fraction);
            double r = MIN(cw, bottom - y - 18) / 2;
            draw_ring(cr, area, look, x + cw / 2, y + r, r - 4, 8, fraction, value, 20);
            set_ink(cr, look, look->muted);
            show_text(cr, area, label, 11, 500, x, y + 2 * r + 2, cw, 1, PANGO_ALIGN_CENTER);
            return;
        }
        y += draw_gauges(cr, area, look, gauges, 0, count, x - 4, y, cw + 8, per_row, ring) + 10;
    }
    if (chart && g_variant_n_children(chart) > 1 && !small) {
        /* A taller widget gives the chart more of its height, and keeps room for its rows or list below. */
        double cap = 120 + (card->rows - 2) * PITCH * 0.6;
        double h = large ? MIN(cap, bottom - y - (n_rows ? 22 * MIN(n_rows, 2) + 8 : 0) - (list ? 60 : 0)) : bottom - y;
        if (h >= 40) {
            const char *label = content_string(w, "chart-label", "");
            if (*label) {
                set_ink(cr, look, look->muted);
                show_text(cr, area, label, 11, 500, x, y, cw, 1, PANGO_ALIGN_LEFT);
                y += 16;
                h -= 16;
            }
            draw_chart(cr, look, chart, x, y, cw, h);
            y += h + 10;
        }
    }
    if (small && n_gauges) return; /* rings fill a small widget */
    if (n_rows && bottom - y >= 20) y += draw_rows(cr, area, card, look, rows, row_ids, x, y, cw, bottom - y) + 6;
    if (list) draw_list(cr, area, card, look, items, sections, x, y, cw, bottom);
}

static gboolean draw_card(GtkWidget *area, cairo_t *cr, gpointer data) {
    Card *card = data;
    Widget *w = widget_by_key(card->key);
    double width = card->cols * PITCH - GAP, height = card->rows * PITCH - GAP;
    Look look = {.light = fg_shell_light()};
    look.ink = look.light ? (Rgb){0.11, 0.11, 0.12} : (Rgb){0.95, 0.95, 0.97};
    look.muted = look.light ? 0.58 : 0.62;
    look.accent = tint_color(content_string(w, "tint", "blue"), look.light);

    if (card->away) return FALSE;
    /* A fixed paints its cards in the order they were added, so a card the pointer moves or resizes would go
     * under the ones after it. They leave out its place instead, and it shows above them. */
    GHashTableIter held_it; gpointer held_value;
    g_hash_table_iter_init(&held_it, card->layer->cards);
    while (g_hash_table_iter_next(&held_it, NULL, &held_value)) {
        Card *held = held_value;
        if (held == card || held->away || !(held->dragging || held->sizing) || card->dragging || card->sizing) continue;
        double hx = held->x - card->x + PAD, hy = held->y - card->y + PAD;
        cairo_rectangle(cr, -PAD, -PAD, width + 4 * PAD, height + 4 * PAD);
        rounded(cr, hx, hy, held->cols * PITCH - GAP, held->rows * PITCH - GAP, RADIUS);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_clip(cr);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    }
    double lift = card->dragging || card->sizing ? 1.6 : 1.0;
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, (look.light ? 0.16 : 0.32) * lift);
    cairo_mask_surface(cr, shadow_for((int)width, (int)height), 0, 0);
    cairo_restore(cr);

    cairo_translate(cr, PAD, PAD);
    cairo_save(cr);
    rounded(cr, 0, 0, width, height, RADIUS);
    cairo_clip(cr);
    cairo_save(cr);
    cairo_translate(cr, -PAD, -PAD);
    gboolean glass = fg_paint_desktop_glass(area, cr);
    cairo_restore(cr);
    /* The veil over the softened picture: light frosted glass, or a smoky one in the dark appearance. */
    if (look.light) cairo_set_source_rgba(cr, 0.97, 0.97, 0.98, glass ? 0.62 : 0.92);
    else cairo_set_source_rgba(cr, 0.11, 0.11, 0.12, glass ? 0.62 : 0.92);
    cairo_paint(cr);
    cairo_pattern_t *sheen = cairo_pattern_create_linear(0, 0, 0, height);
    cairo_pattern_add_color_stop_rgba(sheen, 0, 1, 1, 1, look.light ? 0.18 : 0.05);
    cairo_pattern_add_color_stop_rgba(sheen, 1, 1, 1, 1, 0);
    cairo_set_source(cr, sheen);
    cairo_paint(cr);
    cairo_pattern_destroy(sheen);
    cairo_restore(cr);
    rounded(cr, 0.5, 0.5, width - 1, height - 1, RADIUS - 0.5);
    cairo_set_line_width(cr, 1);
    cairo_set_source_rgba(cr, 1, 1, 1, look.light ? 0.55 : 0.10);
    cairo_stroke(cr);
    if (look.light) {
        rounded(cr, -0.5, -0.5, width + 1, height + 1, RADIUS + 0.5);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.06);
        cairo_stroke(cr);
    }

    g_array_set_size(card->item_boxes, 0);
    g_ptr_array_set_size(card->item_ids, 0);
    double inset = 16, x = inset, y = 14, cw = width - 2 * inset, bottom = height - 14;
    const char *title = content_string(w, "title", w ? w->id : "");
    const char *icon = content_string(w, "icon", "");
    /* The header: the widget's icon and title in its tint. */
    double tx = x;
    if (*icon) {
        show_icon(cr, area, icon, x, y + 1, 14, look.accent, 1);
        tx += 19;
    }
    /* A footnote, such as when it was updated, sits at the right of the header line. */
    const char *footnote = content_string(w, "footnote", "");
    double note_w = 0;
    if (*footnote && card->cols > 1) {
        PangoLayout *probe = text(area, footnote, 11, 500);
        int fw, fh;
        pango_layout_get_pixel_size(probe, &fw, &fh);
        g_object_unref(probe);
        note_w = MIN(fw, cw * 0.45);
        set_ink(cr, &look, look.muted);
        show_text(cr, area, footnote, 11, 500, x + cw - note_w, y + 1, note_w, 1, PANGO_ALIGN_RIGHT);
        note_w += 8;
    }
    set_ink(cr, &look, 0.92);
    show_text(cr, area, title, 12.5, 650, tx, y, cw - (tx - x) - note_w, 1, PANGO_ALIGN_LEFT);
    y += 26;
    if (!w || !w->content) {
        set_ink(cr, &look, look.muted);
        show_text(cr, area, "…", 15, 500, x, (height - 18) / 2, cw, 1, PANGO_ALIGN_CENTER);
        return TRUE;
    }
    g_autoptr(GVariant) items = g_variant_lookup_value(w->content, "items", G_VARIANT_TYPE("a(sss)"));
    g_autoptr(GVariant) sections = g_variant_lookup_value(w->content, "sections", G_VARIANT_TYPE("a(ssa(sss))"));
    if (items && !g_variant_n_children(items)) g_clear_pointer(&items, g_variant_unref);
    if (sections && !g_variant_n_children(sections)) g_clear_pointer(&sections, g_variant_unref);
    gboolean lead = has_lead(w);
    if (card->cols >= 4 && lead && (items || sections)) {
        /* A wide widget: its summary on the left, its list on the right. */
        double lead_w = floor((cw - 25) * 0.36);
        draw_body(cr, area, card, &look, w, x, y, lead_w, bottom, NULL, NULL);
        cairo_rectangle(cr, x + lead_w + 12, y + 2, 1, bottom - y - 4);
        set_ink(cr, &look, look.light ? 0.08 : 0.10);
        cairo_fill(cr);
        draw_list(cr, area, card, &look, items, sections, x + lead_w + 25, y, cw - lead_w - 25, bottom);
        return TRUE;
    }
    draw_body(cr, area, card, &look, w, x, y, cw, bottom, items, sections);
    return TRUE;
}

/* ---- Pointer: click, hover, drag, menu ---- */

static void card_menu(Card *card, GdkEventButton *event);

static void activate_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = fg_plugin_call_finish(result, &error);
    if (!reply && error) fg_plugins_report(data, "desktop-widgets", error->message);
    g_free(data);
}

static void activate(Widget *w, const char *item) {
    if (!bus || !w) return;
    fg_plugin_call(bus, w->plugin, FG_PLUGIN_DESKTOP_WIDGETS, "Activate", g_variant_new("(ss)", w->id, item), NULL,
                   G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, activate_done, g_strdup(w->plugin));
}

static int item_at(Card *card, double x, double y) {
    x -= PAD;
    y -= PAD;
    for (guint i = 0; i + 3 < card->item_boxes->len; i += 4) {
        const double *box = &g_array_index(card->item_boxes, double, i);
        if (x >= box[0] && x < box[2] && y >= box[1] && y < box[3]) return (int)(i / 4);
    }
    return -1;
}

static const char *item_id(Card *card, int index) {
    return index >= 0 && (guint)index < card->item_ids->len ? g_ptr_array_index(card->item_ids, index) : NULL;
}

static gboolean inside_card(Card *card, double x, double y) {
    double width = card->cols * PITCH - GAP, height = card->rows * PITCH - GAP;
    return x >= PAD && y >= PAD && x < PAD + width && y < PAD + height;
}

static void set_cursor(Card *card, const char *name) {
    GdkWindow *window = gtk_widget_get_window(card->area);
    if (!window) return;
    g_autoptr(GdkCursor) cursor = name ? gdk_cursor_new_from_name(gtk_widget_get_display(card->area), name) : NULL;
    gdk_window_set_cursor(window, cursor);
}

static void set_hand(Card *card, gboolean hand) {
    set_cursor(card, hand ? "pointer" : NULL);
}

static const char *edge_cursor(int edge) {
    gboolean h = edge & (RESIZE_LEFT | RESIZE_RIGHT), v = edge & (RESIZE_TOP | RESIZE_BOTTOM);
    if (h && v) return ((edge & RESIZE_RIGHT) != 0) == ((edge & RESIZE_BOTTOM) != 0) ? "nwse-resize" : "nesw-resize";
    return h ? "ew-resize" : v ? "ns-resize" : NULL;
}

/* The edges a card can be resized by: sideways when the widget offers a size of another width, up and down
 * when it offers one of another height. */
static int resizable_edges(Card *card) {
    if (!widget_by_key(card->key) || locked()) return 0;
    return RESIZE_LEFT | RESIZE_RIGHT | RESIZE_TOP | RESIZE_BOTTOM;
}

/* The edges under the pointer, in the card's area: a thin band just inside the card's border, and the shadow
 * right outside it. */
static int edge_at(Card *card, double x, double y) {
    double width = card->cols * PITCH - GAP, height = card->rows * PITCH - GAP, rx = x - PAD, ry = y - PAD;
    if (rx < -5 || ry < -5 || rx > width + 5 || ry > height + 5) return 0;
    int edge = 0;
    if (rx < EDGE_GRIP) edge |= RESIZE_LEFT;
    else if (rx >= width - EDGE_GRIP) edge |= RESIZE_RIGHT;
    if (ry < EDGE_GRIP) edge |= RESIZE_TOP;
    else if (ry >= height - EDGE_GRIP) edge |= RESIZE_BOTTOM;
    /* Corners take a larger grip, as on a window. */
    if (!(edge & (RESIZE_TOP | RESIZE_BOTTOM)) && (edge & (RESIZE_LEFT | RESIZE_RIGHT))) {
        if (ry < 2 * EDGE_GRIP) edge |= RESIZE_TOP;
        else if (ry >= height - 2 * EDGE_GRIP) edge |= RESIZE_BOTTOM;
    } else if (!(edge & (RESIZE_LEFT | RESIZE_RIGHT)) && edge) {
        if (rx < 2 * EDGE_GRIP) edge |= RESIZE_LEFT;
        else if (rx >= width - 2 * EDGE_GRIP) edge |= RESIZE_RIGHT;
    }
    return edge & resizable_edges(card);
}

static void store_position(const char *widget, Layer *layer, int c, int r) {
    g_autoptr(GVariant) old = g_settings_get_value(settings, "positions");
    GVariantBuilder map;
    g_variant_builder_init(&map, G_VARIANT_TYPE("a{s(sii)}"));
    GVariantIter iter;
    const char *key;
    GVariant *value;
    g_variant_iter_init(&iter, old);
    while (g_variant_iter_next(&iter, "{&s@(sii)}", &key, &value)) {
        if (!g_str_equal(key, widget)) g_variant_builder_add(&map, "{s@(sii)}", key, value);
        g_variant_unref(value);
    }
    const char *connector = fg_monitor_connector(layer->monitor);
    g_variant_builder_add(&map, "{s(sii)}", widget, connector ? connector : "", c, r);
    g_settings_set_value(settings, "positions", g_variant_builder_end(&map));
}

static void relayout(void);

/* The stand-in goes, and the card the pointer holds shows again where it was. */
static void forget_ghost(void) {
    Card *ghost = drag_ghost;
    if (!ghost) return;
    drag_ghost = NULL;
    if (drag_source) {
        drag_source->away = FALSE;
        gtk_widget_queue_draw(drag_source->area);
    }
    g_hash_table_remove(ghost->layer->cards, ghost->key);
}

/* A card being moved or resized: its own cell is free while the pointer holds it. */
static gboolean arranging(Card *card) {
    return card->dragging || card->resizing || card == drag_source;
}

/* Where a card of cols x rows with its top-left at x, y on `layer` lands: every other card there keeps its cell,
 * and this one takes the free cell nearest it. Fills `g`, which the caller frees, with the other cards' cells. */
static gboolean landing(Layer *layer, int x, int y, int cols, int rows, Grid *g, int *c, int *r) {
    grid_init(g, layer);
    GHashTableIter it; gpointer value;
    g_hash_table_iter_init(&it, layer->cards);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        Card *other = value;
        if (arranging(other)) continue;
        int oc, orow;
        grid_cell_at(g, other->to_x, other->to_y, other->cols, other->rows, &oc, &orow);
        grid_take(g, oc, orow, other->cols, other->rows, 1);
    }
    int c0, r0;
    grid_cell_at(g, x, y, cols, rows, &c0, &r0);
    *c = *r = 0;
    return grid_nearest(g, c0, r0, cols, rows, c, r);
}

/* ---- The guide while arranging: the free cells, faintly, and an outline where the card will land ---- */

static gboolean guide_wanted(void) {
    return !has_key("show-grid") || g_settings_get_boolean(settings, "show-grid");
}

static void queue_rect(Layer *layer, const GdkRectangle *r) {
    gtk_widget_queue_draw_area(layer->fixed, r->x - 4, r->y - 4, r->width + 8, r->height + 8);
}

static void guide_show(Layer *layer, const GdkRectangle *target) {
    if (!guide_wanted()) return;
    if (!layer->guide) {
        layer->guide = TRUE;
        layer->target = *target;
        gtk_widget_queue_draw(layer->fixed);
    } else if (!gdk_rectangle_equal(&layer->target, target)) {
        queue_rect(layer, &layer->target);
        layer->target = *target;
        queue_rect(layer, &layer->target);
    }
}

/* Hides the guide on every display but `keep`. */
static void guide_hide(Layer *keep) {
    for (guint i = 0; layers && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        if (l == keep || !l->guide) continue;
        l->guide = FALSE;
        gtk_widget_queue_draw(l->fixed);
    }
}

/* Updates the guide for `shown`, the card on its display that the pointer moves or resizes. */
static void guide_follow(Card *shown) {
    Grid g;
    int c, r;
    gboolean room = landing(shown->layer, shown->x, shown->y, shown->cols, shown->rows, &g, &c, &r);
    GdkRectangle target = {0};
    if (room) {
        grid_place(&g, c, r, shown->cols, shown->rows, &target.x, &target.y);
        target.width = shown->cols * PITCH - GAP;
        target.height = shown->rows * PITCH - GAP;
    }
    g_free(g.taken);
    guide_hide(shown->layer);
    if (room) guide_show(shown->layer, &target);
    else guide_hide(NULL);
}

static gboolean draw_guide(GtkWidget *fixed, cairo_t *cr, gpointer data) {
    (void)fixed;
    Layer *layer = data;
    if (!layer->guide) return FALSE;
    gboolean light = fg_shell_light();
    Rgb blue = tint_color("blue", light);
    Grid g;
    int c, r;
    landing(layer, 0, 0, 1, 1, &g, &c, &r);
    /* The free cells: barely there, so the wallpaper stays the picture. */
    for (int row = 0; row < g.rows; row++)
        for (int col = 0; col < g.cols; col++) {
            int cc = g.right ? g.cols - col - 1 : col, rr = g.bottom ? g.rows - row - 1 : row;
            if (g.taken[rr * g.cols + cc]) continue;
            int x = g.origin_x + col * PITCH, y = g.origin_y + row * PITCH;
            const GdkRectangle *t = &layer->target;
            if (x >= t->x && y >= t->y && x < t->x + t->width && y < t->y + t->height) continue;
            rounded(cr, x + 0.5, y + 0.5, CELL - 1, CELL - 1, RADIUS);
            cairo_set_source_rgba(cr, 1, 1, 1, light ? 0.035 : 0.025);
            cairo_fill_preserve(cr);
            cairo_set_line_width(cr, 1);
            cairo_set_source_rgba(cr, 1, 1, 1, light ? 0.12 : 0.08);
            cairo_stroke(cr);
        }
    g_free(g.taken);
    /* Where the card lands: a soft blue well with a fine outline. */
    const GdkRectangle *t = &layer->target;
    rounded(cr, t->x + 0.75, t->y + 0.75, t->width - 1.5, t->height - 1.5, RADIUS);
    cairo_set_source_rgba(cr, blue.r, blue.g, blue.b, light ? 0.14 : 0.20);
    cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 1.5);
    cairo_set_source_rgba(cr, blue.r, blue.g, blue.b, light ? 0.70 : 0.80);
    cairo_stroke(cr);
    return FALSE;
}

static void drop(Card *card) {
    /* Over another display, the stand-in there is where the card goes. */
    Card *shown = drag_ghost ? drag_ghost : card;
    Layer *layer = shown->layer;
    Grid g;
    int c, r;
    gboolean room = landing(layer, shown->x, shown->y, shown->cols, shown->rows, &g, &c, &r);
    g_free(g.taken);
    guide_hide(NULL);
    card->dragging = FALSE;
    gtk_widget_queue_draw(card->area);
    g_autofree char *key = g_strdup(card->key);
    if (shown != card && room) {
        /* The stand-in becomes the card on its display; the one the drag began on goes with the relayout. */
        shown->dragging = FALSE;
        drag_ghost = NULL;
    } else {
        forget_ghost();
    }
    drag_source = NULL;
    if (room) store_position(key, layer, c, r); /* may free card */
    relayout(); /* glides back when nothing changed */
}

/* The pointer in the layout of all displays, from an event on a card. A display's wallpaper window covers it from
 * its top-left, so the pointer within that window is the pointer within the display; while a button is held the
 * card keeps getting the pointer, also past its own display. */
static void pointer_in_layout(Card *card, double x_root, double y_root, int *x, int *y) {
    GdkRectangle bounds;
    gdk_monitor_get_geometry(card->layer->monitor, &bounds);
    int ox = 0, oy = 0;
    GdkWindow *window = gtk_widget_get_window(card->layer->window);
    if (window) gdk_window_get_origin(window, &ox, &oy);
    *x = bounds.x + (int)lround(x_root - ox);
    *y = bounds.y + (int)lround(y_root - oy);
}

static Layer *layer_at(int x, int y) {
    for (guint i = 0; layers && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        GdkRectangle bounds;
        gdk_monitor_get_geometry(l->monitor, &bounds);
        if (x >= bounds.x && y >= bounds.y && x < bounds.x + bounds.width && y < bounds.y + bounds.height) return l;
    }
    return NULL;
}

static void store_size(const char *key, const char *size);
static void move_card(Card *card, int x, int y);

/* Sizes the card's area to cols x rows. Only the card and a thin band around it, the outer edge grip, take the
 * pointer: the shadow around it does not, so it never covers the edge of a neighbour. */
static void card_size(Card *card, int cols, int rows) {
    int width = cols * PITCH - GAP, height = rows * PITCH - GAP, band = MIN(5, GAP / 2);
    gtk_widget_set_size_request(card->area, width + 2 * PAD, height + 2 * PAD);
    cairo_rectangle_int_t hit = {PAD - band, PAD - band, width + 2 * band, height + 2 * band};
    cairo_region_t *region = cairo_region_create_rectangle(&hit);
    gtk_widget_input_shape_combine_region(card->area, region);
    cairo_region_destroy(region);
}

static gboolean card_press(GtkWidget *area, GdkEventButton *event, gpointer data) {
    Card *card = data;
    int edge = event->type == GDK_BUTTON_PRESS && event->button == GDK_BUTTON_PRIMARY ? edge_at(card, event->x, event->y) : 0;
    if (event->type != GDK_BUTTON_PRESS || (!edge && !inside_card(card, event->x, event->y))) return FALSE;
    if (event->button == GDK_BUTTON_SECONDARY) {
        card_menu(card, event);
        return TRUE;
    }
    if (event->button != GDK_BUTTON_PRIMARY) return FALSE;
    (void)area;
    card->pressed = TRUE;
    card->dragging = FALSE;
    card->away = FALSE;
    card->press_x = event->x_root;
    card->press_y = event->y_root;
    int x, y;
    GdkRectangle bounds;
    pointer_in_layout(card, event->x_root, event->y_root, &x, &y);
    gdk_monitor_get_geometry(card->layer->monitor, &bounds);
    card->grab_x = x - bounds.x - card->x;
    card->grab_y = y - bounds.y - card->y;
    card->resizing = edge;
    card->sizing = FALSE;
    if (edge) {
        /* The grab is measured from the edges that move, so the edge stays under the pointer. */
        card->start_x = card->x;
        card->start_y = card->y;
        card->start_w = card->cols * PITCH - GAP;
        card->start_h = card->rows * PITCH - GAP;
        if (edge & RESIZE_RIGHT) card->grab_x -= card->start_w;
        if (edge & RESIZE_BOTTOM) card->grab_y -= card->start_h;
    }
    return TRUE;
}

/* The whole number of cells nearest the size the pointer asks for. The card changes once the pointer is past the
 * middle of the next cell, so it does not flicker at a boundary. */
static int cells_near(double want, int current) {
    int n = (int)lround(want);
    if (n != current && fabs(want - current) < 0.6) n = current;
    return CLAMP(n, 1, MAX_CELLS);
}

/* Resizes the card live, with the pointer at px, py in its display: the edges the pointer holds follow it in
 * whole sizes, and the opposite edges stay put. */
static void resize_to(Card *card, int px, int py) {
    double want_w = card->start_w, want_h = card->start_h;
    if (card->resizing & RESIZE_RIGHT) want_w = px - card->grab_x - card->start_x;
    if (card->resizing & RESIZE_LEFT) want_w = card->start_x + card->start_w - (px - card->grab_x);
    if (card->resizing & RESIZE_BOTTOM) want_h = py - card->grab_y - card->start_y;
    if (card->resizing & RESIZE_TOP) want_h = card->start_y + card->start_h - (py - card->grab_y);
    int cols = cells_near((want_w + GAP) / PITCH, card->cols), rows = cells_near((want_h + GAP) / PITCH, card->rows);
    int width = cols * PITCH - GAP, height = rows * PITCH - GAP;
    int x = card->resizing & RESIZE_LEFT ? card->start_x + card->start_w - width : card->start_x;
    int y = card->resizing & RESIZE_TOP ? card->start_y + card->start_h - height : card->start_y;
    GdkRectangle bounds;
    gdk_monitor_get_geometry(card->layer->monitor, &bounds);
    x = CLAMP(x, 0, MAX(0, bounds.width - width));
    y = CLAMP(y, BAR, MAX(BAR, bounds.height - height));
    Grid g;
    int c, r;
    gboolean room = landing(card->layer, x, y, cols, rows, &g, &c, &r);
    g_free(g.taken);
    if (!room) return; /* that size has no room on this display */
    if (cols != card->cols || rows != card->rows) {
        card->cols = cols;
        card->rows = rows;
        card_size(card, cols, rows);
        gtk_widget_queue_draw(card->area);
    }
    move_card(card, x, y);
    /* The area the card grew into still shows what was there before. */
    gtk_widget_queue_draw_area(card->layer->fixed, x - PAD, y - PAD, width + 2 * PAD, height + 2 * PAD);
    guide_follow(card);
}

/* The resized card keeps its new size and takes the free cell nearest it. */
static void finish_resize(Card *card) {
    Grid g;
    int c, r;
    gboolean room = landing(card->layer, card->x, card->y, card->cols, card->rows, &g, &c, &r);
    g_free(g.taken);
    card->resizing = 0;
    guide_hide(NULL);
    set_cursor(card, NULL);
    /* A preset the widget offers keeps its name, so Settings and the menu show it; any other size is its cells. */
    Widget *w = widget_by_key(card->key);
    g_autofree char *size = g_strdup_printf("%dx%d", card->cols, card->rows);
    for (guint i = 0; w && i < G_N_ELEMENTS(SIZES); i++)
        if (SIZES[i].cols == card->cols && SIZES[i].rows == card->rows && supports_size(w, SIZES[i].name)) {
            g_free(size);
            size = g_strdup(SIZES[i].name);
        }
    g_autofree char *key = g_strdup(card->key);
    Layer *layer = card->layer;
    if (room && size) {
        /* One change for both keys, so the desktop lays out once. */
        g_settings_delay(settings);
        store_size(key, size);
        store_position(key, layer, c, r);
        g_settings_apply(settings); /* may free card */
    }
    relayout(); /* goes back to its old size when there was no room */
}

static void move_card(Card *card, int x, int y) {
    card->x = x;
    card->y = y;
    gtk_fixed_move(GTK_FIXED(card->layer->fixed), card->area, x - PAD, y - PAD);
}

static Card *card_new(Layer *layer, const char *key);

/* The card that shows the drag on display `to`: the pressed card on its own display, else a stand-in there. */
static Card *shown_on(Card *card, Layer *to) {
    if (to == card->layer) {
        forget_ghost();
        return card;
    }
    if (drag_ghost && drag_ghost->layer != to) forget_ghost();
    if (!drag_ghost) {
        if (g_hash_table_lookup(to->cards, card->key)) return NULL;
        Card *ghost = card_new(to, card->key);
        ghost->cols = card->cols;
        ghost->rows = card->rows;
        ghost->dragging = TRUE;
        card_size(ghost, card->cols, card->rows);
        drag_ghost = ghost;
        drag_source = card;
        card->away = TRUE;
        gtk_widget_queue_draw(card->area);
    }
    return drag_ghost;
}

static gboolean card_motion(GtkWidget *area, GdkEventMotion *event, gpointer data) {
    Card *card = data;
    if (card->pressed && card->resizing) {
        double dx = event->x_root - card->press_x, dy = event->y_root - card->press_y;
        if (!card->sizing && !locked() && dx * dx + dy * dy > DRAG_SLOP * DRAG_SLOP) {
            card->sizing = TRUE;
            card->hover = -1;
            if (card->glide_tick) {
                gtk_widget_remove_tick_callback(card->area, card->glide_tick);
                card->glide_tick = 0;
            }
            gtk_widget_queue_draw(area);
        }
        if (card->sizing) {
            int px, py;
            GdkRectangle bounds;
            pointer_in_layout(card, event->x_root, event->y_root, &px, &py);
            gdk_monitor_get_geometry(card->layer->monitor, &bounds);
            resize_to(card, px - bounds.x, py - bounds.y);
        }
        return TRUE;
    }
    if (card->pressed) {
        double dx = event->x_root - card->press_x, dy = event->y_root - card->press_y;
        if (!card->dragging && !locked() && dx * dx + dy * dy > DRAG_SLOP * DRAG_SLOP) {
            card->dragging = TRUE;
            card->hover = -1;
            if (card->glide_tick) {
                gtk_widget_remove_tick_callback(card->area, card->glide_tick);
                card->glide_tick = 0;
            }
            gtk_widget_queue_draw(area);
        }
        if (card->dragging) {
            int px, py;
            pointer_in_layout(card, event->x_root, event->y_root, &px, &py);
            /* Between displays (a gap in the layout), the card stays on the display it was last over. */
            Layer *to = layer_at(px, py);
            if (!to) to = drag_ghost ? drag_ghost->layer : card->layer;
            Card *shown = shown_on(card, to);
            if (!shown) shown = card, to = card->layer;
            GdkRectangle bounds;
            gdk_monitor_get_geometry(to->monitor, &bounds);
            int width = card->cols * PITCH - GAP, height = card->rows * PITCH - GAP;
            move_card(shown, CLAMP(px - bounds.x - card->grab_x, 0, MAX(0, bounds.width - width)),
                      CLAMP(py - bounds.y - card->grab_y, BAR, MAX(BAR, bounds.height - height)));
            guide_follow(shown);
        }
        return TRUE;
    }
    int edge = edge_at(card, event->x, event->y);
    int hover = !edge && inside_card(card, event->x, event->y) ? item_at(card, event->x, event->y) : -1;
    if (edge != card->edge || hover != card->hover) {
        if (hover != card->hover) gtk_widget_queue_draw(area);
        card->edge = edge;
        card->hover = hover;
        if (edge) set_cursor(card, edge_cursor(edge));
        else set_hand(card, hover >= 0);
    }
    return FALSE;
}

static gboolean card_release(GtkWidget *area, GdkEventButton *event, gpointer data) {
    Card *card = data;
    (void)area;
    if (event->button != GDK_BUTTON_PRIMARY || !card->pressed) return FALSE;
    card->pressed = FALSE;
    if (card->resizing) {
        gboolean sized = card->sizing;
        card->sizing = FALSE;
        if (sized) {
            finish_resize(card); /* may free card */
        } else {
            card->resizing = 0;
            set_cursor(card, edge_cursor(card->edge));
        }
        return TRUE;
    }
    if (card->dragging) {
        drop(card); /* may free card */
        return TRUE;
    }
    Widget *w = widget_by_key(card->key);
    g_autofree char *item = g_strdup(item_id(card, item_at(card, event->x, event->y)));
    activate(w, item ? item : "");
    return TRUE;
}

static gboolean card_leave(GtkWidget *area, GdkEventCrossing *event, gpointer data) {
    (void)event;
    Card *card = data;
    if ((card->hover >= 0 || card->edge) && !card->pressed) {
        if (card->hover >= 0) gtk_widget_queue_draw(area);
        card->hover = -1;
        card->edge = 0;
        set_hand(card, FALSE);
    }
    return FALSE;
}

/* ---- The card's menu ---- */

static void run_command(const char *command, GtkWidget *from) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GAppInfo) app = g_app_info_create_from_commandline(command, NULL, G_APP_INFO_CREATE_NONE, &error);
    if (app) fg_shell_launch(app, from);
    else g_warning("Stillo widgets: %s", error->message);
}

static void menu_edit(GtkMenuItem *entry, gpointer data) {
    (void)data;
    g_autofree char *key = g_strdup(g_object_get_data(G_OBJECT(entry), "widget-key"));
    char *slash = key ? strchr(key, '/') : NULL;
    if (slash) *slash = 0;
    g_autofree char *command = key ? g_strdup_printf("stillo-settings --page widgets --plugin %s", key)
                                   : g_strdup("stillo-settings --page widgets");
    /* The Widgets page reads --plugin as the widget plugin to show. */
    run_command(command, GTK_WIDGET(entry));
}

static void store_size(const char *key, const char *size) {
    g_autoptr(GVariant) old = g_settings_get_value(settings, "sizes");
    GVariantBuilder map;
    g_variant_builder_init(&map, G_VARIANT_TYPE("a{ss}"));
    GVariantIter iter;
    const char *k, *v;
    g_variant_iter_init(&iter, old);
    while (g_variant_iter_next(&iter, "{&s&s}", &k, &v))
        if (!g_str_equal(k, key)) g_variant_builder_add(&map, "{ss}", k, v);
    g_variant_builder_add(&map, "{ss}", key, size);
    g_settings_set_value(settings, "sizes", g_variant_builder_end(&map));
}

static void menu_size(GtkMenuItem *entry, gpointer data) {
    store_size(g_object_get_data(G_OBJECT(entry), "widget-key"), data);
}

static void menu_remove(GtkMenuItem *entry, gpointer data) {
    (void)data;
    const char *key = g_object_get_data(G_OBJECT(entry), "widget-key");
    Widget *w = widget_by_key(key);
    g_autofree char *where = w ? placement_of(w->plugin) : NULL;
    if (w && g_strcmp0(where, "both") == 0) {
        /* A plugin shown in both places keeps its top-bar item. */
        g_autoptr(GVariant) old = g_settings_get_value(settings, "placement");
        GVariantBuilder map;
        g_variant_builder_init(&map, G_VARIANT_TYPE("a{ss}"));
        GVariantIter iter;
        const char *k, *v;
        g_variant_iter_init(&iter, old);
        while (g_variant_iter_next(&iter, "{&s&s}", &k, &v))
            if (!g_str_equal(k, w->plugin)) g_variant_builder_add(&map, "{ss}", k, v);
        g_variant_builder_add(&map, "{ss}", w->plugin, "top-bar");
        g_settings_set_value(settings, "placement", g_variant_builder_end(&map));
        return;
    }
    g_auto(GStrv) hidden = g_settings_get_strv(settings, "hidden");
    GStrvBuilder *list = g_strv_builder_new();
    g_strv_builder_addv(list, (const char **)hidden);
    g_strv_builder_add(list, key);
    g_auto(GStrv) updated = g_strv_builder_end(list);
    g_strv_builder_unref(list);
    g_settings_set_strv(settings, "hidden", (const char *const *)updated);
}

static void menu_lock(GtkMenuItem *entry, gpointer data) {
    (void)entry; (void)data;
    fg_desktop_widgets_set_locked(!locked());
}

static void card_menu(Card *card, GdkEventButton *event) {
    Widget *w = widget_by_key(card->key);
    GtkWidget *menu = fg_dock_menu_new();
    guint offered = 0;
    for (guint i = 0; w && i < G_N_ELEMENTS(SIZES); i++) offered += supports_size(w, SIZES[i].name);
    if (offered > 1) {
        const char *current = size_of(w);
        for (guint i = 0; i < G_N_ELEMENTS(SIZES); i++) {
            if (!supports_size(w, SIZES[i].name)) continue;
            gboolean on = g_str_equal(current, SIZES[i].name);
            GtkWidget *row = fg_dock_menu_row(menu, SIZES[i].label, on ? "object-select-symbolic" : NULL);
            g_object_set_data_full(G_OBJECT(row), "widget-key", g_strdup(card->key), g_free);
            g_signal_connect(row, "activate", G_CALLBACK(menu_size), (gpointer)SIZES[i].name);
        }
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    }
    GtkWidget *row = fg_dock_menu_row(menu, "Edit Widget…", "preferences-system-symbolic");
    g_object_set_data_full(G_OBJECT(row), "widget-key", g_strdup(card->key), g_free);
    g_signal_connect(row, "activate", G_CALLBACK(menu_edit), NULL);
    row = fg_dock_menu_row(menu, "Remove Widget", "list-remove-symbolic");
    g_object_set_data_full(G_OBJECT(row), "widget-key", g_strdup(card->key), g_free);
    g_signal_connect(row, "activate", G_CALLBACK(menu_remove), NULL);
    if (has_key("locked")) {
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        row = fg_dock_menu_row(menu, locked() ? "Unlock Widgets" : "Lock Widgets",
                               locked() ? "changes-allow-symbolic" : "changes-prevent-symbolic");
        g_signal_connect(row, "activate", G_CALLBACK(menu_lock), NULL);
    }
    gtk_menu_attach_to_widget(GTK_MENU(menu), card->area, NULL);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
}

/* ---- Cards on the displays ---- */

static void card_free(gpointer data) {
    Card *card = data;
    if (card == drag_ghost) {
        drag_ghost = NULL;
        if (drag_source) {
            drag_source->away = FALSE;
            if (drag_source->area) gtk_widget_queue_draw(drag_source->area);
        }
    }
    if (card == drag_source) {
        drag_source = NULL;
        Card *ghost = drag_ghost;
        drag_ghost = NULL;
        if (ghost) g_hash_table_remove(ghost->layer->cards, ghost->key);
    }
    if (card->glide_tick && card->area) gtk_widget_remove_tick_callback(card->area, card->glide_tick);
    if (card->area) {
        g_signal_handlers_disconnect_by_data(card->area, card);
        gtk_widget_destroy(card->area);
    }
    g_array_unref(card->item_boxes);
    g_ptr_array_unref(card->item_ids);
    g_free(card->key);
    g_free(card);
}

static gboolean glide_step(GtkWidget *area, double eased, gpointer data) {
    (void)area;
    Card *card = data;
    move_card(card, (int)lround(card->from_x + (card->to_x - card->from_x) * eased),
              (int)lround(card->from_y + (card->to_y - card->from_y) * eased));
    if (eased < 1) return G_SOURCE_CONTINUE;
    card->glide_tick = 0;
    return G_SOURCE_REMOVE;
}

static Card *card_new(Layer *layer, const char *key) {
    Card *card = g_new0(Card, 1);
    card->layer = layer;
    card->key = g_strdup(key);
    card->hover = -1;
    card->item_boxes = g_array_new(FALSE, FALSE, sizeof(double));
    card->item_ids = g_ptr_array_new_with_free_func(g_free);
    card->area = gtk_drawing_area_new();
    gtk_widget_add_events(card->area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                                      GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(card->area, "draw", G_CALLBACK(draw_card), card);
    g_signal_connect(card->area, "button-press-event", G_CALLBACK(card_press), card);
    g_signal_connect(card->area, "button-release-event", G_CALLBACK(card_release), card);
    g_signal_connect(card->area, "motion-notify-event", G_CALLBACK(card_motion), card);
    g_signal_connect(card->area, "leave-notify-event", G_CALLBACK(card_leave), card);
    atk_object_set_role(gtk_widget_get_accessible(card->area), ATK_ROLE_PANEL);
    gtk_fixed_put(GTK_FIXED(layer->fixed), card->area, 0, 0);
    gtk_widget_show(card->area);
    g_hash_table_insert(layer->cards, card->key, card);
    return card;
}

static void card_place(Card *card, int cols, int rows, int x, int y, gboolean fresh) {
    if (card->resizing) return; /* the pointer holds its size */
    int want_w = cols * PITCH - GAP + 2 * PAD, want_h = rows * PITCH - GAP + 2 * PAD, have_w, have_h;
    gtk_widget_get_size_request(card->area, &have_w, &have_h);
    /* A new spacing changes the size of a card in pixels, not in cells. */
    gboolean resized = card->cols != cols || card->rows != rows || have_w != want_w || have_h != want_h;
    card->cols = cols;
    card->rows = rows;
    if (resized) card_size(card, cols, rows);
    if (card->dragging) return;
    if (card->to_x == x && card->to_y == y && !fresh && !resized && (card->glide_tick || (card->x == x && card->y == y)))
        return;
    card->to_x = x;
    card->to_y = y;
    card->from_x = card->x;
    card->from_y = card->y;
    guint ms = fresh || resized || !gtk_widget_get_mapped(card->area) ? 0 : 260;
    fg_animate(card->area, &card->glide_tick, ms, FG_OUT_CUBIC, FALSE, glide_step, card);
}

static Layer *layer_for_connector(const char *connector) {
    for (guint i = 0; layers && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        if (g_strcmp0(fg_monitor_connector(l->monitor), connector) == 0) return l;
    }
    return NULL;
}

static Layer *main_layer(void) {
    if (!layers || !layers->len) return NULL;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "preferred-display")) {
        g_autoptr(GSettings) desktop = g_settings_new("org.stillo.desktop");
        g_autofree char *preferred = g_settings_get_string(desktop, "preferred-display");
        Layer *l = *preferred ? layer_for_connector(preferred) : NULL;
        if (l) return l;
    }
    GdkMonitor *primary = gdk_display_get_primary_monitor(gdk_display_get_default());
    for (guint i = 0; primary && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        if (l->monitor == primary) return l;
    }
    return g_ptr_array_index(layers, 0);
}

typedef struct {
    Widget *widget;
    Layer *layer;
    int c, r, cols, rows;
    gboolean placed, orphan; /* orphan: moved by hand to a display that is not there now */
} Slot;

static gint by_provider(gconstpointer a, gconstpointer b) {
    return g_strcmp0(*(const char **)a, *(const char **)b);
}

static void relayout(void) {
    if (!ready || !layers || !settings) return;
    static const int gaps[] = {8, 16, 24};
    if (has_key("spacing")) gap = gaps[CLAMP(g_settings_get_enum(settings, "spacing"), 0, 2)];
    GArray *slots = g_array_new(FALSE, TRUE, sizeof(Slot));
    GPtrArray *providers = g_ptr_array_new();
    GHashTableIter it; gpointer key, value;
    g_hash_table_iter_init(&it, widgets);
    while (g_hash_table_iter_next(&it, &key, NULL)) g_ptr_array_add(providers, key);
    g_ptr_array_sort(providers, by_provider);
    for (guint p = 0; p < providers->len; p++) {
        GPtrArray *list = g_hash_table_lookup(widgets, g_ptr_array_index(providers, p));
        for (guint n = 0; n < list->len; n++) {
            Widget *w = g_ptr_array_index(list, n);
            if (!shown_on_desktop(w)) continue;
            Slot slot = {.widget = w};
            cells_of(size_of(w), &slot.cols, &slot.rows);
            g_array_append_val(slots, slot);
        }
    }
    g_ptr_array_unref(providers);

    Grid *grids = g_new0(Grid, layers->len);
    for (guint i = 0; i < layers->len; i++) grid_init(&grids[i], g_ptr_array_index(layers, i));
    g_autoptr(GVariant) positions = g_settings_get_value(settings, "positions");
    /* Widgets moved by hand first, in their cells; then the rest from the corner of the main display. */
    for (guint s = 0; s < slots->len; s++) {
        Slot *slot = &g_array_index(slots, Slot, s);
        const char *connector;
        int c, r;
        if (!g_variant_lookup(positions, slot->widget->key, "(&sii)", &connector, &c, &r)) continue;
        slot->orphan = !layer_for_connector(connector);
        slot->c = c; slot->r = r;
        for (guint i = 0; i < layers->len; i++) {
            Layer *l = g_ptr_array_index(layers, i);
            if (g_strcmp0(fg_monitor_connector(l->monitor), connector) != 0) continue;
            c = CLAMP(c, 0, MAX(0, grids[i].cols - slot->cols));
            r = CLAMP(r, 0, MAX(0, grids[i].rows - slot->rows));
            if (!grid_fits(&grids[i], c, r, slot->cols, slot->rows) &&
                !grid_nearest(&grids[i], c, r, slot->cols, slot->rows, &c, &r))
                break;
            grid_take(&grids[i], c, r, slot->cols, slot->rows, 1);
            slot->layer = l; slot->c = c; slot->r = r; slot->placed = TRUE;
            break;
        }
    }
    Layer *main = main_layer();
    guint main_index = 0;
    for (guint i = 0; i < layers->len; i++)
        if (g_ptr_array_index(layers, i) == main) main_index = i;
    /* A widget whose display was unplugged waits on the main display, in the free cell nearest its own; its
     * position stays stored, so it goes back when the display returns. */
    for (guint s = 0; s < slots->len && main; s++) {
        Slot *slot = &g_array_index(slots, Slot, s);
        if (slot->placed || !slot->orphan) continue;
        Grid *g = &grids[main_index];
        int c = CLAMP(slot->c, 0, MAX(0, g->cols - slot->cols)), r = CLAMP(slot->r, 0, MAX(0, g->rows - slot->rows));
        if (!grid_fits(g, c, r, slot->cols, slot->rows) && !grid_nearest(g, c, r, slot->cols, slot->rows, &c, &r))
            continue;
        grid_take(g, c, r, slot->cols, slot->rows, 1);
        slot->layer = main; slot->c = c; slot->r = r; slot->placed = TRUE;
    }
    for (guint s = 0; s < slots->len && main; s++) {
        Slot *slot = &g_array_index(slots, Slot, s);
        if (slot->placed) continue;
        if (!grid_auto(&grids[main_index], slot->cols, slot->rows, &slot->c, &slot->r)) continue;
        grid_take(&grids[main_index], slot->c, slot->r, slot->cols, slot->rows, 1);
        slot->layer = main;
        slot->placed = TRUE;
    }
    /* Cards that are no longer wanted, or that moved to another display, go. */
    for (guint i = 0; i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        g_hash_table_iter_init(&it, l->cards);
        while (g_hash_table_iter_next(&it, &key, &value)) {
            gboolean keep = value == drag_ghost; /* the stand-in of a drag in progress */
            for (guint s = 0; s < slots->len && !keep; s++) {
                Slot *slot = &g_array_index(slots, Slot, s);
                keep = slot->placed && slot->layer == l && g_str_equal(slot->widget->key, key);
            }
            if (!keep) g_hash_table_iter_remove(&it);
        }
    }
    for (guint s = 0; s < slots->len; s++) {
        Slot *slot = &g_array_index(slots, Slot, s);
        if (!slot->placed) continue;
        guint index = 0;
        for (guint i = 0; i < layers->len; i++)
            if (g_ptr_array_index(layers, i) == slot->layer) index = i;
        int x, y;
        grid_place(&grids[index], slot->c, slot->r, slot->cols, slot->rows, &x, &y);
        Card *card = g_hash_table_lookup(slot->layer->cards, slot->widget->key);
        gboolean fresh = !card;
        if (!card) card = card_new(slot->layer, slot->widget->key);
        card_place(card, slot->cols, slot->rows, x, y, fresh);
        char *name = g_strdup_printf("%s widget", content_string(slot->widget, "title", slot->widget->id));
        atk_object_set_name(gtk_widget_get_accessible(card->area), name);
        g_free(name);
        gtk_widget_queue_draw(card->area);
    }
    for (guint i = 0; i < layers->len; i++) g_free(grids[i].taken);
    g_free(grids);
    g_array_unref(slots);
}

void fg_desktop_widgets_restyle(void) {
    for (guint i = 0; layers && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        gtk_widget_queue_draw(l->fixed);
    }
}

static void monitor_changed(GdkMonitor *monitor, GParamSpec *property, gpointer data) {
    (void)monitor; (void)property; (void)data;
    relayout();
}

void fg_desktop_widgets_attach(GdkMonitor *monitor, GtkWidget *background) {
    if (!layers) layers = g_ptr_array_new();
    Layer *l = g_new0(Layer, 1);
    l->monitor = g_object_ref(monitor);
    l->window = background;
    l->fixed = gtk_fixed_new();
    l->cards = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, card_free);
    gtk_container_add(GTK_CONTAINER(background), l->fixed);
    /* The fixed draws before the cards in it, so the guide lies under them. */
    g_signal_connect(l->fixed, "draw", G_CALLBACK(draw_guide), l);
    gtk_widget_show(l->fixed);
    g_signal_connect(monitor, "notify::geometry", G_CALLBACK(monitor_changed), NULL);
    g_ptr_array_add(layers, l);
    relayout();
}

void fg_desktop_widgets_detach(GdkMonitor *monitor) {
    for (guint i = 0; layers && i < layers->len; i++) {
        Layer *l = g_ptr_array_index(layers, i);
        if (l->monitor != monitor) continue;
        g_signal_handlers_disconnect_by_func(monitor, monitor_changed, NULL);
        g_signal_handlers_disconnect_by_func(l->fixed, draw_guide, l);
        g_hash_table_unref(l->cards);
        g_object_unref(l->monitor);
        g_ptr_array_remove_index(layers, i);
        g_free(l);
        break;
    }
    relayout(); /* widgets moved there come back to the main display */
}

/* ---- Talking to plugins ---- */

static void widget_free(gpointer data) {
    Widget *w = data;
    g_free(w->key); g_free(w->plugin); g_free(w->id);
    if (w->content) g_variant_unref(w->content);
    g_free(w);
}

typedef struct {
    char *provider;
    GCancellable *cancel;
} Fetch;

static void widgets_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    Fetch *f = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_error_free(error);
        g_object_unref(f->cancel);
        g_free(f->provider);
        g_free(f);
        return;
    }
    if (g_hash_table_lookup(fetching, f->provider) == f->cancel) g_hash_table_remove(fetching, f->provider);
    if (reply) {
        fg_plugins_report(f->provider, "desktop-widgets", NULL);
        GPtrArray *list = g_ptr_array_new_with_free_func(widget_free);
        GVariantIter *iter;
        const char *id;
        GVariant *content;
        g_variant_get(reply, "(a(sa{sv}))", &iter);
        while (g_variant_iter_next(iter, "(&s@a{sv})", &id, &content)) {
            if (!*id || strchr(id, '/')) {
                g_variant_unref(content);
                continue;
            }
            Widget *w = g_new0(Widget, 1);
            w->plugin = g_strdup(f->provider);
            w->id = g_strdup(id);
            w->key = g_strdup_printf("%s/%s", f->provider, id);
            w->content = content;
            g_ptr_array_add(list, w);
        }
        g_variant_iter_free(iter);
        g_variant_unref(reply);
        g_hash_table_replace(widgets, g_strdup(f->provider), list);
        relayout();
    } else {
        g_autofree char *remote = g_dbus_error_get_remote_error(error);
        if (g_strcmp0(remote, "org.freedesktop.DBus.Error.NameHasNoOwner") &&
            g_strcmp0(remote, "org.freedesktop.DBus.Error.ServiceUnknown"))
            fg_plugins_report(f->provider, "desktop-widgets", error->message);
        g_error_free(error);
    }
    g_object_unref(f->cancel);
    g_free(f->provider);
    g_free(f);
}

static void owner_known(GObject *source, GAsyncResult *result, gpointer data) {
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    char *provider = data;
    const char *owner;
    if (reply) {
        g_variant_get(reply, "(&s)", &owner);
        g_hash_table_replace(owners, provider, g_strdup(owner));
    } else g_free(provider);
}

static void fetch(const char *provider) {
    GCancellable *old = g_hash_table_lookup(fetching, provider);
    if (old) g_cancellable_cancel(old);
    Fetch *f = g_new0(Fetch, 1);
    f->provider = g_strdup(provider);
    f->cancel = g_cancellable_new();
    g_hash_table_replace(fetching, g_strdup(provider), g_object_ref(f->cancel));
    fg_plugin_call(bus, provider, FG_PLUGIN_DESKTOP_WIDGETS, "GetWidgets", NULL, G_VARIANT_TYPE("(a(sa{sv}))"),
                   G_DBUS_CALL_FLAGS_NO_AUTO_START, DEADLINE_MS, f->cancel, widgets_ready, f);
    g_dbus_connection_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
                           g_variant_new("(s)", provider), G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL,
                           owner_known, g_strdup(provider));
}

static void refresh(gpointer data) {
    (void)data;
    if (!bus) return;
    g_auto(GStrv) providers = fg_plugins_providers("desktop-widgets");
    GHashTableIter it; gpointer key;
    gboolean dropped = FALSE;
    g_hash_table_iter_init(&it, widgets);
    while (g_hash_table_iter_next(&it, &key, NULL))
        if (!g_strv_contains((const char *const *)providers, key)) {
            g_hash_table_iter_remove(&it);
            dropped = TRUE;
        }
    if (dropped) relayout();
    for (guint n = 0; providers[n]; n++) fetch(providers[n]);
}

static void widgets_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                            const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    GHashTableIter it; gpointer key, value;
    g_hash_table_iter_init(&it, owners);
    while (g_hash_table_iter_next(&it, &key, &value))
        if (g_strcmp0(value, sender) == 0) {
            g_auto(GStrv) providers = fg_plugins_providers("desktop-widgets");
            if (g_strv_contains((const char *const *)providers, key)) fetch(key);
            return;
        }
    refresh(NULL);
}

static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                          const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (*name == ':') return;
    g_auto(GStrv) providers = fg_plugins_providers("desktop-widgets");
    if (!g_strv_contains((const char *const *)providers, name)) return;
    if (*new_owner) fetch(name);
    else g_hash_table_remove(owners, name);
}

static void settings_changed(GSettings *source, const char *key, gpointer data) {
    (void)source; (void)key; (void)data;
    relayout();
}

void fg_desktop_widgets_init(GDBusConnection *connection) {
    if (widgets) return;
    widgets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    owners = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    fetching = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, SCHEMA, TRUE) : NULL;
    if (schema) {
        settings = g_settings_new_full(schema, NULL, NULL);
        g_signal_connect(settings, "changed", G_CALLBACK(settings_changed), NULL);
    }
    ready = TRUE;
    if (!connection || !settings) return;
    bus = g_object_ref(connection);
    g_dbus_connection_signal_subscribe(bus, NULL, "org.stillo.DesktopWidgets1", "WidgetsChanged",
                                       "/org/stillo/DesktopWidgets", NULL, G_DBUS_SIGNAL_FLAGS_NONE, widgets_changed,
                                       NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
                                       "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed, NULL, NULL);
    fg_plugins_watch(refresh, NULL);
    refresh(NULL);
}
