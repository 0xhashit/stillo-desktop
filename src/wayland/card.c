#include "motion.h"
#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gdesktopappinfo.h>
#include <math.h>
#include <string.h>
#include <wlr/render/wlr_texture.h>
#include <gio/gio.h>
#include <libdrm/drm_fourcc.h>
#include <pango/pangocairo.h>
#include <wlr/interfaces/wlr_buffer.h>
#include "../core/art.h"

struct CardBuffer {
    struct wlr_buffer base;
    cairo_surface_t *surface;
};

static void destroy(struct wlr_buffer *base) {
    struct CardBuffer *card = wl_container_of(base, card, base);
    cairo_surface_destroy(card->surface);
    free(card);
}

static bool begin(struct wlr_buffer *base, uint32_t flags, void **data, uint32_t *format, size_t *stride) {
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
        return false;
    struct CardBuffer *card = wl_container_of(base, card, base);
    *data = cairo_image_surface_get_data(card->surface);
    *format = DRM_FORMAT_ARGB8888;
    *stride = cairo_image_surface_get_stride(card->surface);
    return true;
}

static void end(struct wlr_buffer *base) {
    (void)base;
}
static const struct wlr_buffer_impl operations = {
    .destroy = destroy, .begin_data_ptr_access = begin, .end_data_ptr_access = end};

/* The overview's colors for one style. Dark and light follow the Stillo GTK theme (data/themes/meson.build):
 * neutral greys and Apple-like system blue (#0a84ff dark, #007aff light). High contrast matches the shell's
 * high-contrast theme in src/shell/access.c: opaque paper, full ink and a mark color for focus. */
typedef struct {
    double veil[4];               // over the blurred wallpaper
    double fallback[4];           // the backdrop when there is no wallpaper to blur
    double pill[4], pill_text[3], pill_muted[3], pill_edge[4];
    double accent[4], on_accent[3];
    double shadow;                // shadow opacity under window previews, 0 for none
    double thumb_edge[4], window_fill[4], window_edge[4], strip_text[3];
    double ring_width, edge_width;
    bool blur;
} Palette;

static const Palette palettes[] = {
    [FG_WL_STYLE_DARK] = {{0.07, 0.07, 0.08, .30}, {.172, .172, .18, 1}, {.118, .118, .125, .74}, {.949, .949, .969},
                          {.631, .631, .651}, {1, 1, 1, .10}, {.039, .518, 1, 1}, {1, 1, 1}, .75, {1, 1, 1, .22},
                          {1, 1, 1, .34}, {1, 1, 1, .55}, {.949, .949, .969}, 3., 1., true},
    [FG_WL_STYLE_LIGHT] = {{0.20, 0.20, 0.22, .16}, {.82, .82, .84, 1}, {1, 1, 1, .80}, {.114, .114, .122},
                           {.431, .431, .451}, {0, 0, 0, .08}, {0, .478, 1, 1}, {1, 1, 1}, .42, {1, 1, 1, .45},
                           {1, 1, 1, .55}, {1, 1, 1, .85}, {1, 1, 1}, 3., 1., true},
    // #000 paper, #fff ink, #ffd75e mark
    [FG_WL_STYLE_CONTRAST_DARK] = {{0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1, 1},
                                   {1, .843, .369, 1}, {0, 0, 0}, 0, {1, 1, 1, 1}, {0, 0, 0, 1}, {1, 1, 1, 1},
                                   {1, 1, 1}, 4., 2., false},
    // #fff paper, #000 ink, #1a3fbf mark
    [FG_WL_STYLE_CONTRAST_LIGHT] = {{1, 1, 1, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0, 1},
                                    {.102, .247, .749, 1}, {1, 1, 1}, 0, {0, 0, 0, 1}, {1, 1, 1, 1}, {0, 0, 0, 1},
                                    {0, 0, 0}, 4., 2., false},
};

/* The style with the accent of the chosen color theme; high contrast keeps its own mark. */
static const Palette *palette(FgWlStyle style) {
    static Palette tinted[G_N_ELEMENTS(palettes)];
    if ((unsigned)style >= G_N_ELEMENTS(palettes)) style = FG_WL_STYLE_DARK;
    if (style != FG_WL_STYLE_DARK && style != FG_WL_STYLE_LIGHT) return &palettes[style];
    bool light;
    const FgPalette *colors = fg_wl_colors(&light);
    tinted[style] = palettes[style];
    fg_rgb_parts(fg_palette_rgb(colors, style == FG_WL_STYLE_DARK, FG_TONE_ACCENT), tinted[style].accent);
    fg_rgb_parts(fg_palette_rgb(colors, style == FG_WL_STYLE_DARK, FG_TONE_ON_ACCENT), tinted[style].on_accent);
    return &tinted[style];
}

void fg_wl_style_backdrop(FgWlStyle style, float veil[4], float fallback[4], bool *blur) {
    const Palette *p = palette(style);
    for (int i = 0; i < 4; ++i) {
        veil[i] = (float)(p->veil[i] * p->veil[3]); // premultiplied, as wlr_scene_rect expects
        fallback[i] = (float)(p->fallback[i] * p->fallback[3]);
    }
    veil[3] = (float)p->veil[3];
    fallback[3] = (float)p->fallback[3];
    *blur = p->blur;
}

static void set_rgba(cairo_t *cr, const double c[4]) {
    cairo_set_source_rgba(cr, c[0], c[1], c[2], c[3]);
}

static void rounded_box(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MAX(0., MIN(r, MIN(w, h) / 2));
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

/* Hands a finished cairo image to a scene node; the node shows it at the logical size it is given. */
static void publish(struct wlr_scene_buffer *node, cairo_surface_t *surface) {
    struct CardBuffer *card = calloc(1, sizeof(*card));
    if (!card) {
        cairo_surface_destroy(surface);
        return;
    }
    cairo_surface_flush(surface);
    card->surface = surface;
    wlr_buffer_init(&card->base, &operations, cairo_image_surface_get_width(surface),
                    cairo_image_surface_get_height(surface));
    wlr_scene_buffer_set_buffer(node, &card->base);
    wlr_buffer_drop(&card->base);
}

static cairo_surface_t *canvas(int width, int height) {
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(1, width), MAX(1, height));
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return NULL;
    }
    return surface;
}

/* Three box-blur passes over a premultiplied ARGB image approach a Gaussian. Edges repeat their pixels. */
static void blur(cairo_surface_t *surface, int radius) {
    if (radius < 1)
        return;
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface) / 4;
    uint32_t *px = (uint32_t *)cairo_image_surface_get_data(surface);
    int longest = MAX(w, h);
    uint32_t *line = malloc(sizeof(uint32_t) * longest);
    if (!line)
        return;
    int span = 2 * radius + 1;
    for (int pass = 0; pass < 3; ++pass) {
        for (int dir = 0; dir < 2; ++dir) {
            int lines = dir ? w : h, len = dir ? h : w;
            for (int l = 0; l < lines; ++l) {
                uint32_t *base = dir ? px + l : px + (size_t)l * stride;
                int step = dir ? stride : 1;
                for (int i = 0; i < len; ++i)
                    line[i] = base[(size_t)i * step];
                uint32_t sum[4] = {0};
                for (int i = -radius; i <= radius; ++i) {
                    uint32_t v = line[CLAMP(i, 0, len - 1)];
                    for (int c = 0; c < 4; ++c)
                        sum[c] += (v >> (8 * c)) & 0xff;
                }
                for (int i = 0; i < len; ++i) {
                    uint32_t v = 0;
                    for (int c = 0; c < 4; ++c)
                        v |= ((sum[c] + span / 2) / span) << (8 * c);
                    base[(size_t)i * step] = v;
                    uint32_t out = line[CLAMP(i - radius, 0, len - 1)], in = line[CLAMP(i + radius + 1, 0, len - 1)];
                    for (int c = 0; c < 4; ++c)
                        sum[c] += ((in >> (8 * c)) & 0xff) - ((out >> (8 * c)) & 0xff);
                }
            }
        }
    }
    free(line);
    cairo_surface_mark_dirty(surface);
}

/* Interface font family (Inter by default) at a pixel size; the size already includes the output scale. */
static PangoFontDescription *ui_font(double pixels, PangoWeight weight) {
    static GSettings *interface;
    static gboolean looked;
    if (!looked) {
        looked = TRUE;
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema =
            source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "font-name"))
            interface = g_settings_new_full(schema, NULL, NULL);
    }
    g_autofree char *name = interface ? g_settings_get_string(interface, "font-name") : NULL;
    PangoFontDescription *font = pango_font_description_from_string(name && *name ? name : "Inter");
    if (!pango_font_description_get_family(font))
        pango_font_description_set_family(font, "Inter");
    pango_font_description_set_absolute_size(font, pixels * PANGO_SCALE);
    pango_font_description_set_weight(font, weight);
    return font;
}

static PangoLayout *text_layout(cairo_t *cr, const char *label, double pixels, PangoWeight weight, int width) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = ui_font(pixels, weight);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    if (width > 0)
        pango_layout_set_width(layout, width * PANGO_SCALE);
    pango_layout_set_text(layout, label, -1);
    return layout;
}

/* ---- App icons: the compositor has no toolkit, so it looks icons up in the XDG icon directories. ---- */

static char *icon_theme(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "icon-theme"))
        return g_strdup("Adwaita");
    g_autoptr(GSettings) prefs = g_settings_new_full(schema, NULL, NULL);
    return g_settings_get_string(prefs, "icon-theme");
}

static char *find_icon_file(const char *name) {
    if (g_path_is_absolute(name))
        return g_file_test(name, G_FILE_TEST_IS_REGULAR) ? g_strdup(name) : NULL;
    g_autofree char *theme = icon_theme();
    const char *themes[] = {theme, "Papirus", "Adwaita", "hicolor"};
    static const char *const sizes[] = {"scalable", "256x256", "128x128", "96x96", "64x64", "512x512", "48x48", "32x32"};
    static const char *const exts[] = {".svg", ".png"};
    GPtrArray *bases = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(bases, g_build_filename(g_get_home_dir(), ".icons", NULL));
    g_ptr_array_add(bases, g_build_filename(g_get_user_data_dir(), "icons", NULL));
    for (const char *const *d = g_get_system_data_dirs(); *d; ++d)
        g_ptr_array_add(bases, g_build_filename(*d, "icons", NULL));
    /* Apps first; the generic icon for unknown programs is a mimetype icon. */
    static const char *const contexts[] = {"apps", "mimetypes"};
    char *found = NULL;
    for (gsize c = 0; !found && c < G_N_ELEMENTS(contexts); ++c)
        for (gsize t = 0; !found && t < G_N_ELEMENTS(themes); ++t)
            for (guint b = 0; !found && b < bases->len; ++b)
                for (gsize z = 0; !found && z < G_N_ELEMENTS(sizes); ++z)
                    for (gsize e = 0; !found && e < G_N_ELEMENTS(exts); ++e) {
                        g_autofree char *file = g_strconcat(name, exts[e], NULL);
                        char *path = g_build_filename(bases->pdata[b], themes[t], sizes[z], contexts[c], file, NULL);
                        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
                            found = path;
                            continue;
                        }
                        g_free(path);
                        /* Papirus and some others put the size after the context. */
                        path = g_build_filename(bases->pdata[b], themes[t], contexts[c], sizes[z], file, NULL);
                        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
                            found = path;
                        else
                            g_free(path);
                    }
    g_ptr_array_unref(bases);
    for (gsize e = 0; !found && e < G_N_ELEMENTS(exts); ++e) {
        g_autofree char *file = g_strconcat(name, exts[e], NULL);
        for (const char *const *d = g_get_system_data_dirs(); !found && *d; ++d) {
            char *path = g_build_filename(*d, "pixmaps", file, NULL);
            if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
                found = path;
            else
                g_free(path);
        }
    }
    return found;
}

static GDesktopAppInfo *app_for(const char *app_id) {
    if (!app_id || !*app_id)
        return NULL;
    const char *bare = app_id;
    g_autofree char *trimmed = NULL;
    const char *profile = strstr(app_id, "#stillo-profile=");
    if (profile)
        bare = trimmed = g_strndup(app_id, (gsize)(profile - app_id));
    g_autofree char *exact = g_strconcat(bare, ".desktop", NULL);
    GDesktopAppInfo *info = g_desktop_app_info_new(exact);
    if (info)
        return info;
    g_autofree char *lower = g_ascii_strdown(exact, -1);
    if ((info = g_desktop_app_info_new(lower)))
        return info;
    /* X11 classes and short ids: fall back to the desktop-entry search, which also matches StartupWMClass. */
    gchar ***groups = g_desktop_app_info_search(bare);
    for (int i = 0; groups && groups[i] && !info; ++i)
        for (int j = 0; groups[i][j] && !info; ++j)
            info = g_desktop_app_info_new(groups[i][j]);
    for (int i = 0; groups && groups[i]; ++i)
        g_strfreev(groups[i]);
    g_free(groups);
    return info;
}

/* The app's icon as a square image of the given pixel size, or NULL. Cached per app id and size. */
static cairo_surface_t *app_icon(const char *app_id, int pixels) {
    static GHashTable *cache;
    if (!cache)
        cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)cairo_surface_destroy);
    g_autofree char *key = g_strdup_printf("%d:%s", pixels, app_id ? app_id : "");
    cairo_surface_t *cached = g_hash_table_lookup(cache, key);
    if (cached || g_hash_table_contains(cache, key))
        return cached;
    g_autoptr(GDesktopAppInfo) info = app_for(app_id);
    GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
    g_autofree char *path = NULL;
    if (G_IS_FILE_ICON(icon))
        path = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(icon)));
    else if (G_IS_THEMED_ICON(icon)) {
        const char *const *names = g_themed_icon_get_names(G_THEMED_ICON(icon));
        for (int i = 0; names && names[i] && !path; ++i)
            path = find_icon_file(names[i]);
    }
    if (!path && app_id && *app_id) {
        g_autofree char *lower = g_ascii_strdown(app_id, -1);
        path = find_icon_file(lower);
    }
    if (!path)
        path = find_icon_file("application-x-executable");
    cairo_surface_t *surface = NULL;
    GdkPixbuf *pixbuf = path ? gdk_pixbuf_new_from_file_at_scale(path, pixels, pixels, TRUE, NULL) : NULL;
    if (pixbuf && (surface = canvas(pixels, pixels))) {
        cairo_t *cr = cairo_create(surface);
        int pw = gdk_pixbuf_get_width(pixbuf), ph = gdk_pixbuf_get_height(pixbuf);
        int channels = gdk_pixbuf_get_n_channels(pixbuf), rowstride = gdk_pixbuf_get_rowstride(pixbuf);
        const guchar *src = gdk_pixbuf_read_pixels(pixbuf);
        cairo_surface_t *image = canvas(pw, ph);
        if (image) {
            cairo_surface_flush(image);
            unsigned char *dst = cairo_image_surface_get_data(image);
            int dstride = cairo_image_surface_get_stride(image);
            for (int y = 0; y < ph; ++y)
                for (int x = 0; x < pw; ++x) {
                    const guchar *p = src + (size_t)y * rowstride + (size_t)x * channels;
                    unsigned a = channels == 4 ? p[3] : 255;
                    uint32_t v = (a << 24) | ((p[0] * a / 255) << 16) | ((p[1] * a / 255) << 8) | (p[2] * a / 255);
                    *(uint32_t *)(dst + (size_t)y * dstride + (size_t)x * 4) = v;
                }
            cairo_surface_mark_dirty(image);
            cairo_set_source_surface(cr, image, (pixels - pw) / 2., (pixels - ph) / 2.);
            cairo_paint(cr);
            cairo_surface_destroy(image);
        }
        cairo_destroy(cr);
    }
    if (pixbuf)
        g_object_unref(pixbuf);
    g_hash_table_insert(cache, g_steal_pointer(&key), surface);
    return surface;
}

/* ---- Overview pieces ---- */

int fg_wl_label_height(int title, int icon) {
    return MAX(icon + 10, (title * 3 + 1) / 2 + 8);
}

void fg_wl_label_paint(struct wlr_scene_buffer *node, double scale, const char *label, const char *app_id,
                       bool marked, bool minimized, int max_width, int title, int icon_size, FgWlStyle style,
                       int *width, int *height) {
    const Palette *p = palette(style);
    const int HEIGHT = fg_wl_label_height(title, icon_size), ICON = icon_size, SMALL = title - 1;
    const int PAD = HEIGHT * 10 / 28, GAP = MAX(7, title / 2), INSET = MIN(PAD - 2, (HEIGHT - ICON) / 2 + 3);
    *height = HEIGHT;
    max_width = MAX(HEIGHT, max_width);
    cairo_surface_t *measure = canvas(1, 1);
    if (!measure)
        return;
    cairo_t *probe = cairo_create(measure);
    const char *suffix = minimized ? "Minimized" : NULL;
    int suffix_w = 0, text_w = 0;
    PangoLayout *note = NULL;
    if (suffix) {
        note = text_layout(probe, suffix, SMALL, PANGO_WEIGHT_NORMAL, -1);
        pango_layout_get_pixel_size(note, &suffix_w, NULL);
        g_object_unref(note);
        suffix_w += GAP;
    }
    int room = max_width - INSET - PAD - ICON - GAP - suffix_w;
    if (room < 2 * title)
        suffix_w = 0, suffix = NULL, room = max_width - INSET - PAD - ICON - GAP;
    PangoLayout *probe_layout = text_layout(probe, label, title, PANGO_WEIGHT_MEDIUM, MAX(1, room));
    pango_layout_get_pixel_size(probe_layout, &text_w, NULL);
    g_object_unref(probe_layout);
    cairo_destroy(probe);
    cairo_surface_destroy(measure);
    bool icon_only = room < title + 3;
    int w = icon_only ? HEIGHT : MIN(max_width, INSET + PAD + ICON + GAP + text_w + suffix_w);
    *width = w;
    cairo_surface_t *surface = canvas((int)ceil(w * scale), (int)ceil(HEIGHT * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    rounded_box(cr, .5, .5, w - 1, HEIGHT - 1, (HEIGHT - 1) / 2.);
    set_rgba(cr, marked ? p->accent : p->pill);
    cairo_fill_preserve(cr);
    set_rgba(cr, marked ? p->accent : p->pill_edge);
    cairo_set_line_width(cr, p->edge_width);
    cairo_stroke(cr);
    int icon_px = (int)ceil(ICON * scale);
    cairo_surface_t *icon = app_icon(app_id, icon_px);
    double ix = icon_only ? (HEIGHT - ICON) / 2. : INSET;
    if (icon) {
        cairo_save(cr);
        cairo_translate(cr, ix, (HEIGHT - ICON) / 2.);
        cairo_scale(cr, 1. / scale, 1. / scale);
        cairo_set_source_surface(cr, icon, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    if (!icon_only) {
        /* Text is laid out in device pixels so it stays crisp at fractional and 2x scales. */
        cairo_save(cr);
        cairo_scale(cr, 1. / scale, 1. / scale);
        double x = (ix + ICON + GAP) * scale;
        PangoLayout *layout = text_layout(cr, label, title * scale, PANGO_WEIGHT_MEDIUM, (int)(MAX(1, room) * scale));
        int lw, lh;
        pango_layout_get_pixel_size(layout, &lw, &lh);
        const double *ink = marked ? p->on_accent : p->pill_text;
        cairo_set_source_rgb(cr, ink[0], ink[1], ink[2]);
        cairo_move_to(cr, x, (HEIGHT * scale - lh) / 2.);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
        if (suffix) {
            PangoLayout *extra = text_layout(cr, suffix, SMALL * scale, PANGO_WEIGHT_NORMAL, -1);
            int ew, eh;
            pango_layout_get_pixel_size(extra, &ew, &eh);
            const double *muted = marked ? p->on_accent : p->pill_muted;
            cairo_set_source_rgba(cr, muted[0], muted[1], muted[2], marked ? .8 : 1.);
            cairo_move_to(cr, x + lw + GAP * scale, (HEIGHT * scale - eh) / 2.);
            pango_cairo_show_layout(cr, extra);
            g_object_unref(extra);
        }
        cairo_restore(cr);
    }
    cairo_destroy(cr);
    publish(node, surface);
}

void fg_wl_ring_paint(struct wlr_scene_buffer *node, int width, int height, double scale, int radius, int gap,
                      FgWlStyle style) {
    const Palette *p = palette(style);
    double line = p->ring_width, outer = gap + line;
    int w = width + (int)(2 * outer), h = height + (int)(2 * outer);
    cairo_surface_t *surface = canvas((int)ceil(w * scale), (int)ceil(h * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    rounded_box(cr, line / 2, line / 2, w - line, h - line, radius + gap + line / 2);
    set_rgba(cr, p->accent);
    cairo_set_line_width(cr, line);
    cairo_stroke(cr);
    cairo_destroy(cr);
    publish(node, surface);
}

void fg_wl_border_paint(struct wlr_scene_buffer *node, int width, int height, double scale, int radius, int line,
                        const double rgba[4], bool inside) {
    int w = inside ? width : width + 2 * line, h = inside ? height : height + 2 * line;
    cairo_surface_t *surface = canvas((int)ceil(w * scale), (int)ceil(h * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    double r = inside ? MAX(0., radius - line / 2.) : radius + line / 2.;
    rounded_box(cr, line / 2., line / 2., w - line, h - line, r);
    set_rgba(cr, rgba);
    cairo_set_line_width(cr, line);
    cairo_stroke(cr);
    cairo_destroy(cr);
    publish(node, surface);
    wlr_scene_buffer_set_dest_size(node, w, h);
}

void fg_wl_close_paint(struct wlr_scene_buffer *node, int size, double scale, bool lit, FgWlStyle style) {
    const Palette *p = palette(style);
    cairo_surface_t *surface = canvas((int)ceil(size * scale), (int)ceil(size * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    double c = size / 2., r = c - 1;
    cairo_arc(cr, c, c, r, 0, 2 * G_PI);
    if (lit)
        set_rgba(cr, p->accent);
    else
        cairo_set_source_rgba(cr, p->pill[0], p->pill[1], p->pill[2], MAX(p->pill[3], .92));
    cairo_fill_preserve(cr);
    set_rgba(cr, lit ? p->accent : p->pill_edge);
    cairo_set_line_width(cr, p->edge_width);
    cairo_stroke(cr);
    /* The cross of the window title bars (fg_wl_titlebar_paint), a little bolder over pictures. */
    double arm = size * .17;
    cairo_move_to(cr, c - arm, c - arm);
    cairo_line_to(cr, c + arm, c + arm);
    cairo_move_to(cr, c + arm, c - arm);
    cairo_line_to(cr, c - arm, c + arm);
    const double *ink = lit ? p->on_accent : p->pill_text;
    cairo_set_source_rgba(cr, ink[0], ink[1], ink[2], 1);
    cairo_set_line_width(cr, 1.75);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_stroke(cr);
    cairo_destroy(cr);
    publish(node, surface);
    wlr_scene_buffer_set_dest_size(node, size, size);
}

int fg_wl_ring_outset(FgWlStyle style, int gap) {
    return gap + (int)palette(style)->ring_width;
}

/* A soft shadow under a window preview of the given size. It is drawn at a quarter of its size and the
 * scene stretches it: a blurred image loses nothing by that. Returns the margin around the preview. */
int fg_wl_shadow_paint(struct wlr_scene_buffer *node, int width, int height, int radius, FgWlStyle style) {
    const Palette *p = palette(style);
    enum { MARGIN = 52, Q = 4, DROP = 8 };
    if (p->shadow <= 0) {
        wlr_scene_buffer_set_buffer(node, NULL);
        return MARGIN;
    }
    int w = (width + 2 * MARGIN) / Q, h = (height + 2 * MARGIN) / Q;
    cairo_surface_t *surface = canvas(w, h);
    if (!surface)
        return MARGIN;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, 1. / Q, 1. / Q);
    /* A wide faint shadow plus a tight darker one under the edges. */
    rounded_box(cr, MARGIN + 4, MARGIN + DROP, width - 8, height - 4, radius);
    cairo_set_source_rgba(cr, 0, 0, 0, p->shadow);
    cairo_fill(cr);
    cairo_destroy(cr);
    blur(surface, 16 / Q);
    publish(node, surface);
    return MARGIN;
}

/* The wallpaper behind the overview, softened: a small copy of the background texture is blurred and the
 * scene stretches it over the output. *thumb receives a sharper copy for the workspace thumbnails. */
struct wlr_buffer *fg_wl_backdrop_new(struct wlr_texture *texture, cairo_surface_t **thumb) {
    *thumb = NULL;
    if (!texture || texture->width < 8 || texture->height < 8)
        return NULL;
    int w = (int)texture->width, h = (int)texture->height;
    cairo_surface_t *full = canvas(w, h);
    if (!full)
        return NULL;
    cairo_surface_flush(full);
    bool read = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
        .data = cairo_image_surface_get_data(full),
        .format = DRM_FORMAT_ARGB8888,
        .stride = (uint32_t)cairo_image_surface_get_stride(full),
    });
    if (!read) {
        cairo_surface_destroy(full);
        return NULL;
    }
    cairo_surface_mark_dirty(full);
    /* Wallpapers are opaque; a buffer without alpha (XRGB) reads back with an undefined alpha byte. */
    unsigned char *data = cairo_image_surface_get_data(full);
    int stride = cairo_image_surface_get_stride(full);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            data[(size_t)y * stride + (size_t)x * 4 + 3] = 0xff;
    cairo_surface_mark_dirty(full);
    int tw = MAX(16, MIN(480, w / 6)), th = MAX(10, tw * h / w);
    cairo_surface_t *small = canvas(tw, th);
    if (small) {
        cairo_t *cr = cairo_create(small);
        cairo_scale(cr, (double)tw / w, (double)th / h);
        cairo_set_source_surface(cr, full, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_destroy(cr);
    }
    cairo_surface_destroy(full);
    if (!small)
        return NULL;
    int bw = MAX(8, tw / 3), bh = MAX(6, th / 3);
    cairo_surface_t *soft = canvas(bw, bh);
    if (soft) {
        cairo_t *cr = cairo_create(soft);
        cairo_scale(cr, (double)bw / tw, (double)bh / th);
        cairo_set_source_surface(cr, small, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_destroy(cr);
        blur(soft, MAX(2, bw / 40));
        /* A little more saturation keeps colors alive under the veil, as frosted glass does. */
        cairo_surface_flush(soft);
        unsigned char *px = cairo_image_surface_get_data(soft);
        int ss = cairo_image_surface_get_stride(soft);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                unsigned char *q = px + (size_t)y * ss + (size_t)x * 4;
                double l = .0722 * q[0] + .7152 * q[1] + .2126 * q[2];
                for (int c = 0; c < 3; ++c)
                    q[c] = (unsigned char)CLAMP(l + (q[c] - l) * 1.25, 0., 255.);
            }
        cairo_surface_mark_dirty(soft);
    }
    *thumb = small;
    if (!soft)
        return NULL;
    struct CardBuffer *card = calloc(1, sizeof(*card));
    if (!card) {
        cairo_surface_destroy(soft);
        return NULL;
    }
    card->surface = soft;
    wlr_buffer_init(&card->base, &operations, bw, bh);
    return &card->base;
}

/* A workspace thumbnail: the wallpaper in miniature with a rounded shape for each window. The current
 * workspace carries the accent ring; the label sits underneath. */
void fg_wl_workspace_paint(struct wlr_scene_buffer *node, int width, int height, double scale, const char *label,
                           const FgRect *windows, int count, unsigned flags, cairo_surface_t *wallpaper,
                           FgWlStyle style) {
    const Palette *p = palette(style);
    bool target = flags & FG_WL_THUMB_TARGET, current = (flags & FG_WL_THUMB_CURRENT) || target;
    enum { LABEL = 20 };
    int thumb_h = MAX(8, height - LABEL);
    cairo_surface_t *surface = canvas((int)ceil(width * scale), (int)ceil(height * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    double ring = current ? p->ring_width : 0, inset = ring + (current ? 2 : 0);
    double x0 = inset, y0 = inset, w = width - 2 * inset, h = thumb_h - 2 * inset;
    double r = 7;
    if (current) {
        rounded_box(cr, ring / 2, ring / 2, width - ring, thumb_h - ring, r + inset - ring / 2);
        set_rgba(cr, p->accent);
        cairo_set_line_width(cr, ring);
        cairo_stroke(cr);
    }
    cairo_save(cr);
    rounded_box(cr, x0, y0, w, h, r);
    cairo_clip_preserve(cr);
    if (wallpaper && p->blur) {
        int ww = cairo_image_surface_get_width(wallpaper), wh = cairo_image_surface_get_height(wallpaper);
        cairo_save(cr);
        cairo_translate(cr, x0, y0);
        cairo_scale(cr, w / ww, h / wh);
        cairo_set_source_surface(cr, wallpaper, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_restore(cr);
    } else {
        set_rgba(cr, p->fallback);
        cairo_fill_preserve(cr);
    }
    cairo_new_path(cr);
    double sx = w / MAX(1, width), sy = h / MAX(1, thumb_h);
    for (int i = 0; i < count; ++i) {
        FgRect q = windows[i];
        rounded_box(cr, x0 + q.x * sx, y0 + q.y * sy, MAX(3., q.width * sx), MAX(3., q.height * sy), 2.5);
        set_rgba(cr, p->window_fill);
        cairo_fill_preserve(cr);
        set_rgba(cr, p->window_edge);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    if (target) {
        /* A window dragged over this desktop tints it with the accent. */
        rounded_box(cr, x0, y0, w, h, r);
        cairo_set_source_rgba(cr, p->accent[0], p->accent[1], p->accent[2], p->blur ? .30 : .45);
        cairo_fill(cr);
    }
    cairo_restore(cr);
    rounded_box(cr, x0 + .5, y0 + .5, w - 1, h - 1, r);
    set_rgba(cr, p->thumb_edge);
    cairo_set_line_width(cr, p->edge_width);
    cairo_stroke(cr);
    cairo_scale(cr, 1. / scale, 1. / scale);
    PangoLayout *layout = text_layout(cr, label, 12 * scale, current ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_MEDIUM,
                                      (int)(width * scale));
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    int lh;
    pango_layout_get_pixel_size(layout, NULL, &lh);
    /* A soft dark halo keeps the label readable over any wallpaper. */
    const double *ink = p->strip_text;
    if (p->blur) {
        cairo_move_to(cr, 0, (thumb_h + 4) * scale + 1);
        cairo_set_source_rgba(cr, 0, 0, 0, .45);
        pango_cairo_show_layout(cr, layout);
    }
    cairo_move_to(cr, 0, (thumb_h + 4) * scale);
    cairo_set_source_rgba(cr, ink[0], ink[1], ink[2], current ? 1. : .82);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_destroy(cr);
    publish(node, surface);
}

void fg_wl_add_paint(struct wlr_scene_buffer *node, int width, int height, double scale, bool target,
                     FgWlStyle style) {
    const Palette *p = palette(style);
    enum { LABEL = 20 };
    int thumb_h = MAX(8, height - LABEL);
    cairo_surface_t *surface = canvas((int)ceil(width * scale), (int)ceil(height * scale));
    if (!surface)
        return;
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    double inset = p->ring_width + 2, x0 = inset, y0 = inset, w = width - 2 * inset, h = thumb_h - 2 * inset;
    rounded_box(cr, x0, y0, w, h, 7);
    if (target)
        cairo_set_source_rgba(cr, p->accent[0], p->accent[1], p->accent[2], p->blur ? .45 : 1);
    else
        set_rgba(cr, p->pill);
    cairo_fill_preserve(cr);
    set_rgba(cr, target ? p->accent : p->thumb_edge);
    cairo_set_line_width(cr, target ? p->ring_width : p->edge_width);
    cairo_stroke(cr);
    /* The plus sign. */
    double arm = MIN(w, h) * .16, cx = x0 + w / 2, cy = y0 + h / 2;
    cairo_move_to(cr, cx - arm, cy);
    cairo_line_to(cr, cx + arm, cy);
    cairo_move_to(cr, cx, cy - arm);
    cairo_line_to(cr, cx, cy + arm);
    const double *ink = target ? p->on_accent : p->pill_text;
    cairo_set_source_rgba(cr, ink[0], ink[1], ink[2], 1);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_stroke(cr);
    cairo_scale(cr, 1. / scale, 1. / scale);
    PangoLayout *layout = text_layout(cr, "New Desktop", 12 * scale, PANGO_WEIGHT_MEDIUM, (int)(width * scale));
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    const double *text = p->strip_text;
    if (p->blur) {
        cairo_move_to(cr, 0, (thumb_h + 4) * scale + 1);
        cairo_set_source_rgba(cr, 0, 0, 0, .45);
        pango_cairo_show_layout(cr, layout);
    }
    cairo_move_to(cr, 0, (thumb_h + 4) * scale);
    cairo_set_source_rgba(cr, text[0], text[1], text[2], target ? 1. : .82);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_destroy(cr);
    publish(node, surface);
}

/* ---- Title bars for X11 apps without a frame of their own (decor.c); same look as the Xorg bars (src/x11/decor.c). ---- */

static GSettings *interface_settings(void) {
    static GSettings *interface;
    static gboolean looked;
    if (!looked) {
        looked = TRUE;
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) schema =
            source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
        if (schema && g_settings_schema_has_key(schema, "color-scheme"))
            interface = g_settings_new_full(schema, NULL, NULL);
    }
    return interface;
}

static bool prefers_light(void) {
    GSettings *interface = interface_settings();
    g_autofree char *scheme = interface ? g_settings_get_string(interface, "color-scheme") : NULL;
    return scheme && g_str_equal(scheme, "prefer-light");
}

const FgPalette *fg_wl_colors(bool *light) {
    *light = prefers_light();
    return fg_palette_current(interface_settings());
}

static void hex_rgb(cairo_t *cr, unsigned v, double alpha) {
    cairo_set_source_rgba(cr, ((v >> 16) & 255) / 255., ((v >> 8) & 255) / 255., (v & 255) / 255., alpha);
}

static void bar_glyph(cairo_t *cr, FgDecorButton which, bool maximized, double cx, double cy) {
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    switch (which) {
    case FG_DECOR_MINIMIZE:
        cairo_move_to(cr, cx - 4.5, cy + 3.5);
        cairo_line_to(cr, cx + 4.5, cy + 3.5);
        break;
    case FG_DECOR_MAXIMIZE:
        if (maximized) { /* restore: two overlapping squares */
            cairo_rectangle(cr, cx - 4.5, cy - 2.25, 6.75, 6.75);
            cairo_move_to(cr, cx - 2.25, cy - 4.5);
            cairo_line_to(cr, cx + 4.5, cy - 4.5);
            cairo_line_to(cr, cx + 4.5, cy + 2.25);
        } else {
            cairo_rectangle(cr, cx - 4.5, cy - 4.5, 9, 9);
        }
        break;
    case FG_DECOR_CLOSE:
        cairo_move_to(cr, cx - 4, cy - 4);
        cairo_line_to(cr, cx + 4, cy + 4);
        cairo_move_to(cr, cx + 4, cy - 4);
        cairo_line_to(cr, cx - 4, cy + 4);
        break;
    default:
        return;
    }
    cairo_stroke(cr);
}

FgRect fg_wl_titlebar_button(int width, FgDecorButton which) {
    int slot = which == FG_DECOR_CLOSE ? 0 : which == FG_DECOR_MAXIMIZE ? 1 : 2;
    int x = width - FG_DECOR_MARGIN - FG_DECOR_BUTTON - slot * (FG_DECOR_BUTTON + FG_DECOR_GAP);
    return (FgRect){x, (FG_DECOR_HEIGHT - FG_DECOR_BUTTON) / 2, FG_DECOR_BUTTON, FG_DECOR_BUTTON};
}

void fg_wl_titlebar_paint(struct wlr_scene_buffer *node, int width, double scale, const char *title, bool active,
                          bool maximized, bool rounded, FgDecorButton hover, FgDecorButton pressed) {
    int h = FG_DECOR_HEIGHT;
    cairo_surface_t *surface = canvas((int)ceil(width * scale), (int)ceil(h * scale));
    if (!surface)
        return;
    bool light;
    const FgPalette *p = fg_wl_colors(&light);
    unsigned bar = fg_palette_rgb(p, !light, active ? FG_TONE_SURFACE : light ? FG_TONE_BACKGROUND : FG_TONE_VIEW);
    unsigned ink = fg_palette_rgb(p, !light, FG_TONE_INK), muted = fg_palette_rgb(p, !light, FG_TONE_MUTED);
    unsigned line = fg_palette_rgb(p, !light, FG_TONE_BORDER), accent = fg_palette_rgb(p, !light, FG_TONE_ACCENT);
    cairo_t *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    /* Rounded on top when the window floats, so the bar continues the window's rounded corners. */
    double r = rounded ? 10 : 0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, width - r, r, r, -G_PI_2, 0);
    cairo_line_to(cr, width, h);
    cairo_line_to(cr, 0, h);
    cairo_arc(cr, r, r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
    hex_rgb(cr, bar, 1);
    cairo_fill(cr);
    hex_rgb(cr, line, 1);
    cairo_rectangle(cr, 0, h - 1, width, 1);
    cairo_fill(cr);

    int buttons_left = fg_wl_titlebar_button(width, FG_DECOR_MINIMIZE).x - FG_DECOR_GAP;
    for (FgDecorButton b = FG_DECOR_MINIMIZE; b <= FG_DECOR_CLOSE; b++) {
        FgRect box = fg_wl_titlebar_button(width, b);
        double cx = box.x + box.width / 2.0, cy = box.y + box.height / 2.0;
        bool lit = hover == b || pressed == b;
        bool blue = lit && b == FG_DECOR_CLOSE;
        if (lit) {
            cairo_arc(cr, cx, cy, FG_DECOR_BUTTON / 2.0, 0, 2 * G_PI);
            if (blue) hex_rgb(cr, accent, pressed == b ? 0.8 : 1);
            else hex_rgb(cr, ink, pressed == b ? 0.18 : 0.10);
            cairo_fill(cr);
        }
        if (blue) hex_rgb(cr, fg_palette_rgb(p, !light, FG_TONE_ON_ACCENT), 1);
        else hex_rgb(cr, active ? ink : muted, 1);
        bar_glyph(cr, b, maximized, cx, cy);
    }

    int room = 2 * (buttons_left - width / 2);
    if (title && *title && room > 40) {
        PangoLayout *layout = text_layout(cr, title, 13, PANGO_WEIGHT_BOLD, room);
        pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
        int tw, th;
        pango_layout_get_pixel_size(layout, &tw, &th);
        hex_rgb(cr, active ? ink : muted, 1);
        cairo_move_to(cr, (width - room) / 2.0, (h - th) / 2.0);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }
    cairo_destroy(cr);
    publish(node, surface);
    wlr_scene_buffer_set_dest_size(node, width, h);
}

/* ---- Shared with the window switcher on both backends (src/core/art.h) ---- */

cairo_surface_t *fg_art_app_icon(const char *app_id, int pixels) {
    return app_icon(app_id, pixels);
}

char *fg_art_app_name(const char *app_id) {
    g_autoptr(GDesktopAppInfo) info = app_for(app_id);
    const char *name = info ? g_app_info_get_name(G_APP_INFO(info)) : NULL;
    return name && *name ? g_strdup(name) : NULL;
}

void fg_art_blur(cairo_surface_t *surface, int radius) {
    blur(surface, radius);
}

PangoLayout *fg_art_text(cairo_t *cr, const char *text, double pixels, int weight, int width) {
    return text_layout(cr, text, pixels, (PangoWeight)weight, width);
}
