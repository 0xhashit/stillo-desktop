/* How the window switcher looks: a frosted, rounded panel in neutral grey with the system blue for the
 * selection, Inter for text, as the overview and the GTK theme (data/themes) draw them. Both backends paint
 * with these functions; only live window previews are drawn differently (scene nodes on Wayland, copies of
 * window pixmaps on Xorg). */
#include "switcher.h"
#include "art.h"
#include "palette.h"
#include <cairo.h>
#include <gio/gio.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <string.h>

typedef struct {
    double tint[4];      /* over the frosted backdrop */
    double solid[4];     /* without a backdrop */
    double edge[4];      /* hairline around the panel */
    double sheen[4];     /* a lighter line along the inside of the top edge */
    double text[3], muted[3];
    double accent[3];
    double select[4];    /* the selection box's fill */
    double ring;         /* its accent outline */
    double frame[4];     /* behind a preview: shows while a window has nothing drawn yet */
    double ghost[4];     /* the stacked cards behind an app with several windows */
    double count[4], count_text[3];
    double shadow;
} Look;

static const Look looks[] = {
    [FG_SWITCH_DARK] = {{.13, .13, .14, .58}, {.17, .17, .18, .94}, {1, 1, 1, .13}, {1, 1, 1, .07},
                        {.949, .949, .969}, {.631, .631, .651}, {.039, .518, 1}, {1, 1, 1, .10}, 2.5,
                        {1, 1, 1, .06}, {1, 1, 1, .10}, {1, 1, 1, .16}, {.949, .949, .969}, .45},
    [FG_SWITCH_LIGHT] = {{.965, .965, .972, .62}, {.93, .93, .94, .95}, {0, 0, 0, .10}, {1, 1, 1, .55},
                         {.114, .114, .122}, {.431, .431, .451}, {0, .478, 1}, {0, 0, 0, .06}, 2.5,
                         {0, 0, 0, .05}, {0, 0, 0, .08}, {0, 0, 0, .08}, {.114, .114, .122}, .22},
    [FG_SWITCH_CONTRAST_DARK] = {{0, 0, 0, 1}, {0, 0, 0, 1}, {1, 1, 1, 1}, {0, 0, 0, 0}, {1, 1, 1}, {1, 1, 1},
                                 {1, .843, .369}, {1, .843, .369, .18}, 4, {1, 1, 1, .12}, {1, 1, 1, .35},
                                 {1, 1, 1, 1}, {0, 0, 0}, 0},
    [FG_SWITCH_CONTRAST_LIGHT] = {{1, 1, 1, 1}, {1, 1, 1, 1}, {0, 0, 0, 1}, {0, 0, 0, 0}, {0, 0, 0}, {0, 0, 0},
                                  {.102, .247, .749}, {.102, .247, .749, .12}, 4, {0, 0, 0, .10}, {0, 0, 0, .35},
                                  {0, 0, 0, 1}, {1, 1, 1}, 0},
};

enum { PREVIEW_RADIUS = 10, CARD_RADIUS = 16, CAPTION_ICON = 18, SHADOW_MARGIN = 44 };

/* The accent of the chosen color theme, read with the look when the switcher opens. */
static const FgPalette *colors = &fg_palettes[0];

static const Look *look(FgSwitchLook l) {
    static Look tinted;
    if ((unsigned)l >= G_N_ELEMENTS(looks)) l = FG_SWITCH_DARK;
    if (l != FG_SWITCH_DARK && l != FG_SWITCH_LIGHT) return &looks[l];
    tinted = looks[l];
    fg_rgb_parts(fg_palette_rgb(colors, l == FG_SWITCH_DARK, FG_TONE_ACCENT), tinted.accent);
    return &tinted;
}

FgSwitchLook fg_switch_look(void) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    if (!schemas) return FG_SWITCH_DARK;
    bool light = false, contrast = false;
    g_autoptr(GSettingsSchema) interface = g_settings_schema_source_lookup(schemas, "org.gnome.desktop.interface", TRUE);
    if (interface && g_settings_schema_has_key(interface, "color-scheme")) {
        g_autoptr(GSettings) prefs = g_settings_new_full(interface, NULL, NULL);
        g_autofree char *scheme = g_settings_get_string(prefs, "color-scheme");
        light = g_str_equal(scheme, "prefer-light");
        colors = fg_palette_current(prefs);
    }
    g_autoptr(GSettingsSchema) a11y = g_settings_schema_source_lookup(schemas, "org.gnome.desktop.a11y.interface", TRUE);
    if (a11y && g_settings_schema_has_key(a11y, "high-contrast")) {
        g_autoptr(GSettings) prefs = g_settings_new_full(a11y, NULL, NULL);
        contrast = g_settings_get_boolean(prefs, "high-contrast");
    }
    if (contrast) return light ? FG_SWITCH_CONTRAST_LIGHT : FG_SWITCH_CONTRAST_DARK;
    return light ? FG_SWITCH_LIGHT : FG_SWITCH_DARK;
}

int fg_switch_preview_radius(void) {
    return PREVIEW_RADIUS;
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MAX(0., MIN(r, MIN(w, h) / 2));
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

static void rgba(cairo_t *cr, const double c[4]) {
    cairo_set_source_rgba(cr, c[0], c[1], c[2], c[3]);
}

/* Device pixels per logical pixel of the current cairo transformation. */
static double device_scale(cairo_t *cr) {
    double x = 1, y = 0;
    cairo_user_to_device_distance(cr, &x, &y);
    return MAX(1., hypot(x, y));
}

cairo_surface_t *fg_switch_frost(cairo_surface_t *behind) {
    if (!behind) return NULL;
    int w = cairo_image_surface_get_width(behind), h = cairo_image_surface_get_height(behind);
    if (w < 2 || h < 2) {
        cairo_surface_destroy(behind);
        return NULL;
    }
    /* An eighth of the size, blurred: stretched back up, it reads as frosted glass. */
    int sw = MAX(2, w / 8), sh = MAX(2, h / 8), pad = 6;
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sw + 2 * pad, sh + 2 * pad);
    cairo_t *cr = cairo_create(small);
    cairo_translate(cr, pad, pad);
    cairo_scale(cr, (double)sw / w, (double)sh / h);
    cairo_set_source_surface(cr, behind, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_identity_matrix(cr);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(behind);
    fg_art_blur(small, 4);
    /* A little more colour, as vibrancy does, so the glass does not look washed out. */
    cairo_surface_flush(small);
    unsigned char *px = cairo_image_surface_get_data(small);
    int stride = cairo_image_surface_get_stride(small);
    for (int y = 0; y < sh + 2 * pad; ++y) {
        uint32_t *row = (uint32_t *)(px + (size_t)y * stride);
        for (int x = 0; x < sw + 2 * pad; ++x) {
            uint32_t v = row[x];
            double r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
            double grey = .299 * r + .587 * g + .114 * b;
            r = CLAMP(grey + (r - grey) * 1.45, 0, 255);
            g = CLAMP(grey + (g - grey) * 1.45, 0, 255);
            b = CLAMP(grey + (b - grey) * 1.45, 0, 255);
            row[x] = (0xffu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
    cairo_surface_mark_dirty(small);
    /* Crop the padding off, which only kept the blur from darkening at the edges. */
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sw, sh);
    cr = cairo_create(out);
    cairo_set_source_surface(cr, small, -pad, -pad);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(small);
    return out;
}

void fg_switch_paint_panel(cairo_t *cr, const FgSwitchLayout *layout, FgSwitchLook which, cairo_surface_t *frost) {
    const Look *p = look(which);
    double w = layout->width, h = layout->height, r = layout->radius;
    cairo_save(cr);
    rounded(cr, 0, 0, w, h, r);
    cairo_clip(cr);
    if (frost && p->shadow > 0) {
        cairo_save(cr);
        int fw = cairo_image_surface_get_width(frost), fh = cairo_image_surface_get_height(frost);
        cairo_scale(cr, w / fw, h / fh);
        cairo_set_source_surface(cr, frost, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
        cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
        cairo_paint(cr);
        cairo_restore(cr);
        rgba(cr, p->tint);
    } else {
        rgba(cr, p->solid);
    }
    cairo_paint(cr);
    /* The sheen: light catching the glass's upper edge. */
    if (p->sheen[3] > 0) {
        cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, 28);
        cairo_pattern_add_color_stop_rgba(g, 0, p->sheen[0], p->sheen[1], p->sheen[2], p->sheen[3]);
        cairo_pattern_add_color_stop_rgba(g, 1, p->sheen[0], p->sheen[1], p->sheen[2], 0);
        cairo_set_source(cr, g);
        cairo_rectangle(cr, 0, 0, w, 28);
        cairo_fill(cr);
        cairo_pattern_destroy(g);
    }
    cairo_restore(cr);
    double line = which >= FG_SWITCH_CONTRAST_DARK ? 2 : 1;
    rounded(cr, line / 2, line / 2, w - line, h - line, r - line / 2);
    rgba(cr, p->edge);
    cairo_set_line_width(cr, line);
    cairo_stroke(cr);
}

int fg_switch_shadow_margin(void) {
    return SHADOW_MARGIN;
}

void fg_switch_paint_shadow(cairo_t *cr, const FgSwitchLayout *layout, FgSwitchLook which) {
    const Look *p = look(which);
    if (p->shadow <= 0) return;
    /* Painted small and blurred, then stretched back: a soft shadow costs next to nothing. */
    enum { Q = 4 };
    int w = (layout->width + 2 * SHADOW_MARGIN) / Q, h = (layout->height + 2 * SHADOW_MARGIN) / Q;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(1, w), MAX(1, h));
    cairo_t *sc = cairo_create(s);
    cairo_scale(sc, 1. / Q, 1. / Q);
    rounded(sc, SHADOW_MARGIN + 6, SHADOW_MARGIN + 14, layout->width - 12, layout->height - 6, layout->radius);
    cairo_set_source_rgba(sc, 0, 0, 0, p->shadow);
    cairo_fill(sc);
    cairo_destroy(sc);
    fg_art_blur(s, 24 / Q);
    cairo_save(cr);
    cairo_scale(cr, Q, Q);
    cairo_set_source_surface(cr, s, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(s);
}

void fg_switch_paint_highlight(cairo_t *cr, FgRect r, FgSwitchLook which) {
    const Look *p = look(which);
    double line = p->ring;
    rounded(cr, r.x, r.y, r.width, r.height, CARD_RADIUS);
    rgba(cr, p->select);
    cairo_fill(cr);
    rounded(cr, r.x + line / 2, r.y + line / 2, r.width - line, r.height - line, CARD_RADIUS - line / 2);
    cairo_set_source_rgb(cr, p->accent[0], p->accent[1], p->accent[2]);
    cairo_set_line_width(cr, line);
    cairo_stroke(cr);
}

char *fg_switch_app_label(const FgSwitchWindow *w) {
    g_autofree char *name = fg_art_app_name(w->app_id);
    if (!name) {
        /* No desktop entry: tidy the app id ("org.gnome.Nautilus" -> "Nautilus"). */
        const char *id = w->app_id && *w->app_id ? w->app_id : "App";
        const char *dot = strrchr(id, '.');
        name = g_strdup(dot && dot[1] ? dot + 1 : id);
        if (g_ascii_islower(name[0])) name[0] = g_ascii_toupper(name[0]);
    }
    const char *profile = fg_switch_profile_name(w->profile);
    return profile ? g_strdup_printf("%s · %s", name, profile) : g_steal_pointer(&name);
}

/* The label an entry shows: its window's title, or its app's name when apps are grouped. */
static char *entry_label(const FgSwitchList *l, size_t e) {
    const FgSwitchWindow *w = fg_switch_face(l, e);
    if (!w) return g_strdup("");
    bool apps = l->prefs.group == FG_SWITCH_GROUP_APPS && l->expanded < 0 && !l->single_app;
    if (apps || !w->title || !*w->title) return fg_switch_app_label(w);
    return g_strdup(w->title);
}

static void paint_icon(cairo_t *cr, const char *app_id, double x, double y, double size) {
    double scale = device_scale(cr);
    int px = (int)ceil(size * scale);
    cairo_surface_t *icon = fg_art_app_icon(app_id, px);
    if (!icon) return;
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, size / cairo_image_surface_get_width(icon), size / cairo_image_surface_get_height(icon));
    cairo_set_source_surface(cr, icon, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* Text laid out in device pixels, so it stays crisp at 2x and fractional scales. Returns its logical width. */
static double text_at(cairo_t *cr, const char *text, double size, int weight, double x, double y, double height,
                      double max_width, const double ink[3], double alpha, bool centre) {
    double scale = device_scale(cr);
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, 1. / scale, 1. / scale);
    PangoLayout *layout = fg_art_text(cr, text, size * scale, weight, (int)(MAX(1, max_width) * scale));
    int lw, lh;
    pango_layout_get_pixel_size(layout, &lw, &lh);
    double tx = centre ? (max_width * scale - lw) / 2 : 0;
    cairo_set_source_rgba(cr, ink[0], ink[1], ink[2], alpha);
    cairo_move_to(cr, tx, (height * scale - lh) / 2);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_restore(cr);
    return lw / scale;
}

static double text_width(cairo_t *cr, const char *text, double size, int weight) {
    double scale = device_scale(cr);
    PangoLayout *layout = fg_art_text(cr, text, size * scale, weight, -1);
    int lw;
    pango_layout_get_pixel_size(layout, &lw, NULL);
    g_object_unref(layout);
    return lw / scale;
}

/* A count of windows in a small pill: "3". */
static void paint_count(cairo_t *cr, const Look *p, size_t count, double cx, double cy) {
    char text[16];
    g_snprintf(text, sizeof text, "%zu", count);
    double tw = text_width(cr, text, 11, PANGO_WEIGHT_SEMIBOLD);
    double h = 18, w = MAX(h, tw + 12);
    rounded(cr, cx - w / 2, cy - h / 2, w, h, h / 2);
    rgba(cr, p->count);
    cairo_fill(cr);
    text_at(cr, text, 11, PANGO_WEIGHT_SEMIBOLD, cx - w / 2, cy - h / 2, h, w, p->count_text, 1, true);
}

static void paint_caption(cairo_t *cr, const Look *p, const FgSwitchList *l, size_t e, FgRect box) {
    const FgSwitchWindow *w = fg_switch_face(l, e);
    g_autofree char *label = entry_label(l, e);
    size_t count = l->entries[e].count;
    bool grouped = count > 1;
    const char *note = w->minimized && !grouped ? "Minimized" : NULL;
    double icon = CAPTION_ICON, gap = 6;
    double note_w = note ? text_width(cr, note, 12, PANGO_WEIGHT_NORMAL) + gap : 0;
    double count_w = grouped ? 24 : 0;
    double room = box.width - icon - gap - note_w - count_w;
    if (room < 30) note = NULL, note_w = 0, room = box.width - icon - gap - count_w;
    double label_w = MIN(room, text_width(cr, label, 13, PANGO_WEIGHT_MEDIUM));
    double total = icon + gap + label_w + note_w + count_w;
    double x = box.x + MAX(0., (box.width - total) / 2);
    paint_icon(cr, w->app_id, x, box.y + (box.height - icon) / 2, icon);
    x += icon + gap;
    text_at(cr, label, 13, PANGO_WEIGHT_MEDIUM, x, box.y, box.height, MAX(1, room), p->text, 1, false);
    x += label_w;
    if (note) {
        text_at(cr, note, 12, PANGO_WEIGHT_NORMAL, x + gap, box.y, box.height, note_w, p->muted, 1, false);
        x += note_w;
    }
    if (grouped) paint_count(cr, p, count, x + count_w / 2 + 2, box.y + box.height / 2);
}

void fg_switch_paint_content(cairo_t *cr, const FgSwitchList *l, const FgSwitchLayout *layout, FgSwitchLook which,
                             double scale, FgSwitchPreviewFn preview, void *data) {
    (void)scale;
    const Look *p = look(which);
    bool icons = l->prefs.style == FG_SWITCH_STYLE_ICONS;
    for (size_t e = 0; e < layout->count && e < l->entry_count; ++e) {
        const FgSwitchCell *c = &layout->cells[e];
        const FgSwitchWindow *w = fg_switch_face(l, e);
        if (!w) continue;
        FgRect b = c->preview;
        if (icons) {
            paint_icon(cr, w->app_id, b.x, b.y, b.width);
            if (l->entries[e].count > 1)
                paint_count(cr, p, l->entries[e].count, b.x + b.width - 6, b.y + 8);
            continue;
        }
        /* Several windows of one app: the cards behind it peek out above. */
        if (l->entries[e].count > 1) {
            for (int k = 2; k >= 1; --k) {
                double inset = 10. * k, lift = 5. * k;
                rounded(cr, b.x + inset, b.y - lift, b.width - 2 * inset, b.height, PREVIEW_RADIUS);
                cairo_set_source_rgba(cr, p->ghost[0], p->ghost[1], p->ghost[2], p->ghost[3] * (k == 1 ? 1. : .6));
                cairo_fill(cr);
            }
        }
        rounded(cr, b.x, b.y, b.width, b.height, PREVIEW_RADIUS);
        rgba(cr, p->frame);
        cairo_fill(cr);
        /* A preview not drawn yet shows the app's icon in its frame. */
        double big = MIN(48., MIN(b.width, b.height) * .45);
        if (!preview) paint_icon(cr, w->app_id, b.x + (b.width - big) / 2, b.y + (b.height - big) / 2, big);
        if (preview) {
            cairo_save(cr);
            rounded(cr, b.x, b.y, b.width, b.height, PREVIEW_RADIUS);
            cairo_clip(cr);
            preview(cr, w, b, data);
            cairo_restore(cr);
        }
        paint_caption(cr, p, l, e, c->caption);
    }
    if (icons && l->selected < l->entry_count) {
        g_autofree char *label = entry_label(l, l->selected);
        FgRect t = layout->title;
        text_at(cr, label, 15, PANGO_WEIGHT_SEMIBOLD, t.x, t.y, t.height, t.width, p->text, 1, true);
    }
}
