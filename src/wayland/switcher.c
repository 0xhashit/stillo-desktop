/* The Alt+Tab window switcher on Wayland. The compositor draws it: a frosted panel centred on the display
 * under the pointer, with a live preview (or the icon) of each window or app and a selection that glides
 * from one to the next. It stays open while the shortcut's modifiers are held and focuses the selection when
 * they are released; a quick tap switches at once without showing the panel. What is listed and how it looks
 * come from src/core/switcher.c and switcher-paint.c, which the Xorg window manager uses too. */
#define _POSIX_C_SOURCE 200809L
#include "motion.h"
#include "../core/gesture.h"
#include "../core/switcher.h"
#include <cairo.h>
#include <gio/gio.h>
#include <libdrm/drm_fourcc.h>
#include <math.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <xkbcommon/xkbcommon-keysyms.h>

struct Switcher {
    struct Desktop *desktop;
    FgSwitchList list;
    FgSwitchLayout layout;
    FgSwitchLook look;
    uint32_t mods;             /* released, they choose the selection */
    struct wlr_output *output;
    FgRect panel;              /* in layout coordinates */
    double scale;
    bool shown;
    struct wl_event_source *delay, *refresh;
    struct wlr_scene_tree *tree;
    struct wlr_scene_buffer *shadow, *glass, *highlight, *content;
    struct Snapshot **images;  /* one per entry, previews style */
    size_t image_count;
    struct wlr_box *crops;
    /* Motion: the panel fades in, and the selection box glides between entries on a spring. */
    double appear;
    FgGlide appear_glide;
    bool appearing;
    FgRect box_from, box_to, box_shown;
    FgGlide box_glide;
    bool gliding;
    int painted_w, painted_h;  /* the size the selection box was painted at */
    size_t painted_selection;  /* icons style: the title under the icons follows the selection */
};

/* ---- Painting into scene buffers ---- */

struct Paint {
    struct wlr_buffer base;
    cairo_surface_t *surface;
};

static void paint_destroy(struct wlr_buffer *base) {
    struct Paint *p = wl_container_of(base, p, base);
    cairo_surface_destroy(p->surface);
    free(p);
}

static bool paint_begin(struct wlr_buffer *base, uint32_t flags, void **data, uint32_t *format, size_t *stride) {
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) return false;
    struct Paint *p = wl_container_of(base, p, base);
    *data = cairo_image_surface_get_data(p->surface);
    *format = DRM_FORMAT_ARGB8888;
    *stride = (size_t)cairo_image_surface_get_stride(p->surface);
    return true;
}

static void paint_end(struct wlr_buffer *base) {
    (void)base;
}

static const struct wlr_buffer_impl paint_impl = {
    .destroy = paint_destroy, .begin_data_ptr_access = paint_begin, .end_data_ptr_access = paint_end};

/* A canvas for a node of the given logical size, with cairo set up in logical units. */
static cairo_t *begin_paint(double scale, int width, int height, cairo_surface_t **surface) {
    *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MAX(1, (int)ceil(width * scale)),
                                          MAX(1, (int)ceil(height * scale)));
    cairo_t *cr = cairo_create(*surface);
    cairo_scale(cr, scale, scale);
    return cr;
}

static void finish_paint(struct wlr_scene_buffer *node, cairo_t *cr, cairo_surface_t *surface, int width,
                         int height) {
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    struct Paint *p = calloc(1, sizeof(*p));
    if (!p) {
        cairo_surface_destroy(surface);
        return;
    }
    p->surface = surface;
    wlr_buffer_init(&p->base, &paint_impl, cairo_image_surface_get_width(surface),
                    cairo_image_surface_get_height(surface));
    wlr_scene_buffer_set_buffer(node, &p->base);
    wlr_buffer_drop(&p->base);
    wlr_scene_buffer_set_dest_size(node, width, height);
}

/* ---- Frosted glass: a small copy of whatever lies behind the panel, blurred ---- */

struct Behind {
    cairo_t *cr;
    FgRect area;
};

/* Reads a scene buffer's pixels: a client's texture, or one of our own painted buffers. */
static cairo_surface_t *buffer_image(struct Desktop *d, struct wlr_buffer *buffer, struct wlr_box src) {
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, src.width, src.height);
    if (cairo_surface_status(image) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(image);
        return NULL;
    }
    cairo_surface_flush(image);
    bool ok = false;
    struct wlr_client_buffer *client = wlr_client_buffer_get(buffer);
    struct wlr_texture *texture = client ? client->texture : NULL;
    if (texture) {
        ok = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
            .data = cairo_image_surface_get_data(image), .format = DRM_FORMAT_ARGB8888,
            .stride = (uint32_t)cairo_image_surface_get_stride(image), .src_box = src});
    } else {
        void *data;
        uint32_t format;
        size_t stride;
        if (wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
            if (format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888) {
                unsigned char *dst = cairo_image_surface_get_data(image);
                int dst_stride = cairo_image_surface_get_stride(image);
                for (int y = 0; y < src.height; ++y)
                    memcpy(dst + (size_t)y * dst_stride, (unsigned char *)data + (size_t)(src.y + y) * stride + (size_t)src.x * 4,
                           (size_t)src.width * 4);
                ok = true;
            }
            wlr_buffer_end_data_ptr_access(buffer);
        }
    }
    (void)d;
    if (!ok) {
        cairo_surface_destroy(image);
        return NULL;
    }
    /* A buffer without alpha (XRGB, as most wallpapers) can read back with an empty alpha byte: then it is
     * opaque. A real ARGB buffer always has some coverage. */
    unsigned char *px = cairo_image_surface_get_data(image);
    int stride = cairo_image_surface_get_stride(image);
    bool any = false;
    for (int y = 0; y < src.height && !any; ++y)
        for (int x = 0; x < src.width && !any; ++x) any = px[(size_t)y * stride + (size_t)x * 4 + 3] != 0;
    if (!any)
        for (int y = 0; y < src.height; ++y)
            for (int x = 0; x < src.width; ++x) px[(size_t)y * stride + (size_t)x * 4 + 3] = 0xff;
    cairo_surface_mark_dirty(image);
    return image;
}

static void behind_buffer(struct wlr_scene_buffer *b, int lx, int ly, void *data) {
    struct Behind *f = data;
    struct wlr_buffer *buffer = b->buffer;
    if (!buffer || buffer->width < 1 || buffer->height < 1) return;
    int dw = b->dst_width > 0 ? b->dst_width : buffer->width, dh = b->dst_height > 0 ? b->dst_height : buffer->height;
    /* The part of the buffer under the panel, in its own pixels. */
    int x0 = MAX(lx, f->area.x), y0 = MAX(ly, f->area.y);
    int x1 = MIN(lx + dw, f->area.x + f->area.width), y1 = MIN(ly + dh, f->area.y + f->area.height);
    if (x1 <= x0 || y1 <= y0) return;
    struct wlr_fbox source = b->src_box;
    if (wlr_fbox_empty(&source) || b->transform != WL_OUTPUT_TRANSFORM_NORMAL)
        source = (struct wlr_fbox){0, 0, buffer->width, buffer->height};
    double kx = source.width / dw, ky = source.height / dh;
    struct wlr_box src = {(int)floor(source.x + (x0 - lx) * kx), (int)floor(source.y + (y0 - ly) * ky), 0, 0};
    src.width = MIN((int)ceil((x1 - x0) * kx), buffer->width - src.x);
    src.height = MIN((int)ceil((y1 - y0) * ky), buffer->height - src.y);
    if (src.width < 1 || src.height < 1 || src.x < 0 || src.y < 0) return;
    cairo_surface_t *image = buffer_image(NULL, buffer, src);
    if (!image) return;
    cairo_save(f->cr);
    cairo_translate(f->cr, x0 - f->area.x, y0 - f->area.y);
    cairo_scale(f->cr, (double)(x1 - x0) / src.width, (double)(y1 - y0) / src.height);
    cairo_set_source_surface(f->cr, image, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(f->cr), CAIRO_FILTER_FAST);
    cairo_paint_with_alpha(f->cr, b->opacity);
    cairo_restore(f->cr);
    cairo_surface_destroy(image);
}

static cairo_surface_t *frost(struct Switcher *s) {
    FgSwitchLook look = s->look;
    if (look == FG_SWITCH_CONTRAST_DARK || look == FG_SWITCH_CONTRAST_LIGHT) return NULL;
    struct Desktop *d = s->desktop;
    /* Half the logical size is plenty: it is blurred much further. */
    int w = MAX(2, s->panel.width / 2), h = MAX(2, s->panel.height / 2);
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(image);
    cairo_set_source_rgb(cr, .2, .2, .21);
    cairo_paint(cr);
    cairo_scale(cr, (double)w / s->panel.width, (double)h / s->panel.height);
    struct Behind f = {cr, s->panel};
    /* Every visible node: the wallpaper, windows, bar and dock, in stacking order (the panel is not up yet). */
    wlr_scene_node_for_each_buffer(&d->normal_tree->node, behind_buffer, &f);
    cairo_destroy(cr);
    return fg_switch_frost(image);
}

/* ---- Listing ---- */

static const char *app_of(struct Window *w) {
    const char *id = w->xdg ? w->xdg->app_id : w->x11->class;
    if ((!id || !*id) && w->x11) id = w->x11->instance;
    return id ? id : "";
}

static const char *title_of(struct Window *w) {
    const char *t = w->xdg ? w->xdg->title : w->x11->title;
    return t ? t : "";
}

static int output_index(struct Desktop *d, struct wlr_output *output) {
    int i = 0;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &d->layout->outputs, link) {
        if (lo->output == output) return i;
        ++i;
    }
    return -1;
}

static int window_output(struct Desktop *d, struct Window *w) {
    FgRect g = fg_wl_geometry(w);
    struct wlr_output *o = wlr_output_layout_output_at(d->layout, g.x + g.width / 2., g.y + g.height / 2.);
    if (!o) o = wlr_output_layout_output_at(d->layout, g.x + 1., g.y + 1.);
    return o ? output_index(d, o) : -1;
}

static bool switchable(struct Window *w) {
    return w->mapped && !(w->x11 && w->x11->override_redirect);
}

/* ---- Showing ---- */

static void place_previews(struct Switcher *s, float alpha);

static void paint_highlight(struct Switcher *s, FgRect r) {
    if (r.width == s->painted_w && r.height == s->painted_h) return;
    s->painted_w = r.width;
    s->painted_h = r.height;
    cairo_surface_t *surface;
    cairo_t *cr = begin_paint(s->scale, r.width, r.height, &surface);
    fg_switch_paint_highlight(cr, (FgRect){0, 0, r.width, r.height}, s->look);
    finish_paint(s->highlight, cr, surface, r.width, r.height);
}

static void paint_content(struct Switcher *s) {
    cairo_surface_t *surface;
    cairo_t *cr = begin_paint(s->scale, s->layout.width, s->layout.height, &surface);
    fg_switch_paint_content(cr, &s->list, &s->layout, s->look, s->scale, NULL, NULL);
    finish_paint(s->content, cr, surface, s->layout.width, s->layout.height);
    s->painted_selection = s->list.selected;
}

/* Applies the current motion to every node. */
static void draw(struct Switcher *s) {
    if (!s->shown) return;
    float a = (float)CLAMP(s->appear, 0., 1.);
    /* A short rise as it fades in. */
    wlr_scene_node_set_position(&s->tree->node, s->panel.x, s->panel.y + (int)lround((1. - a) * 8));
    wlr_scene_buffer_set_opacity(s->shadow, a);
    wlr_scene_buffer_set_opacity(s->glass, a);
    wlr_scene_buffer_set_opacity(s->content, a);
    FgRect r = s->box_shown;
    paint_highlight(s, r);
    wlr_scene_node_set_position(&s->highlight->node, r.x, r.y);
    wlr_scene_buffer_set_dest_size(s->highlight, r.width, r.height);
    wlr_scene_buffer_set_opacity(s->highlight, a);
    place_previews(s, a);
}

/* The window preview fitted inside its box, keeping the window's shape. */
static FgRect fitted(FgRect box, struct wlr_box crop) {
    double k = MIN((double)box.width / MAX(1, crop.width), (double)box.height / MAX(1, crop.height));
    int w = MAX(1, (int)lround(crop.width * k)), h = MAX(1, (int)lround(crop.height * k));
    return (FgRect){box.x + (box.width - w) / 2, box.y + (box.height - h) / 2, w, h};
}

static void place_previews(struct Switcher *s, float alpha) {
    for (size_t e = 0; e < s->image_count; ++e) {
        if (!s->images[e] || e >= s->layout.count) continue;
        const FgSwitchWindow *face = fg_switch_face(&s->list, e);
        FgRect r = fitted(s->layout.cells[e].preview, s->crops[e]);
        float dim = face && face->minimized ? .62f : 1.f;
        fg_wl_snapshot_place_rounded(s->images[e], r, alpha * dim, fg_switch_preview_radius());
    }
}

/* Live previews: copy each window's newest buffers a few times a second. */
static int refresh(void *data) {
    struct Switcher *s = data;
    bool changed = false;
    for (size_t e = 0; e < s->image_count; ++e) {
        const FgSwitchWindow *face = fg_switch_face(&s->list, e);
        if (!face || !s->images[e]) continue;
        struct Window *w = face->handle;
        struct wlr_box crop = fg_wl_window_crop(w);
        if (!wlr_box_equal(&crop, &s->crops[e])) {
            s->crops[e] = crop;
            changed = true;
        }
        changed |= fg_wl_snapshot_update(s->images[e], fg_wl_surface(w), crop, true);
    }
    if (changed) place_previews(s, (float)CLAMP(s->appear, 0., 1.));
    wl_event_source_timer_update(s->refresh, 100);
    return 0;
}

static void drop_scene(struct Switcher *s) {
    for (size_t e = 0; e < s->image_count; ++e) fg_wl_snapshot_destroy(s->images[e]);
    free(s->images);
    free(s->crops);
    s->images = NULL;
    s->crops = NULL;
    s->image_count = 0;
    if (s->tree) wlr_scene_node_destroy(&s->tree->node);
    s->tree = NULL;
    s->shown = false;
}

static void start_glide(struct Switcher *s, FgRect to) {
    s->box_from = s->box_shown;
    s->box_to = to;
    if (!s->shown || !fg_motion_enabled()) {
        s->box_shown = to;
        s->gliding = false;
        return;
    }
    fg_glide_start(&s->box_glide, 0., 0., 1., g_get_monotonic_time());
    s->gliding = true;
    fg_wl_request_frames(s->desktop);
}

static void selection_changed(struct Switcher *s) {
    if (!s->shown) return;
    start_glide(s, fg_switch_highlight_box(&s->layout, s->list.selected));
    if (s->list.prefs.style == FG_SWITCH_STYLE_ICONS && s->painted_selection != s->list.selected) paint_content(s);
    draw(s);
}

static void build_scene(struct Switcher *s) {
    struct Desktop *d = s->desktop;
    struct wlr_box box;
    wlr_output_layout_get_box(d->layout, s->output, &box);
    struct Monitor *m = s->output ? s->output->data : NULL;
    struct wlr_box usable = m && m->usable.width > 0 ? m->usable : box;
    s->scale = MAX(1.f, s->output ? s->output->scale : 1.f);
    int margin = CLAMP(MIN(usable.width, usable.height) / 18, 24, 64);
    fg_switch_layout_free(&s->layout);
    fg_switch_layout(&s->layout, &s->list, usable.width - 2 * margin, usable.height - 2 * margin);
    s->panel = (FgRect){usable.x + (usable.width - s->layout.width) / 2, usable.y + (usable.height - s->layout.height) / 2,
                        s->layout.width, s->layout.height};
    cairo_surface_t *behind = frost(s);
    s->tree = wlr_scene_tree_create(d->switcher_tree);
    if (!s->tree) {
        if (behind) cairo_surface_destroy(behind);
        return;
    }
    wlr_scene_node_set_position(&s->tree->node, s->panel.x, s->panel.y);
    s->shadow = wlr_scene_buffer_create(s->tree, NULL);
    s->glass = wlr_scene_buffer_create(s->tree, NULL);
    s->highlight = wlr_scene_buffer_create(s->tree, NULL);
    s->content = wlr_scene_buffer_create(s->tree, NULL);
    if (!s->shadow || !s->glass || !s->highlight || !s->content) {
        if (behind) cairo_surface_destroy(behind);
        drop_scene(s);
        return;
    }
    int margin_shadow = fg_switch_shadow_margin();
    cairo_surface_t *surface;
    /* The shadow is soft enough to be drawn at the logical size whatever the output's scale. */
    cairo_t *cr = begin_paint(1., s->layout.width + 2 * margin_shadow, s->layout.height + 2 * margin_shadow, &surface);
    fg_switch_paint_shadow(cr, &s->layout, s->look);
    finish_paint(s->shadow, cr, surface, s->layout.width + 2 * margin_shadow, s->layout.height + 2 * margin_shadow);
    wlr_scene_node_set_position(&s->shadow->node, -margin_shadow, -margin_shadow);
    cr = begin_paint(s->scale, s->layout.width, s->layout.height, &surface);
    fg_switch_paint_panel(cr, &s->layout, s->look, behind);
    finish_paint(s->glass, cr, surface, s->layout.width, s->layout.height);
    if (behind) cairo_surface_destroy(behind);
    paint_content(s);
    if (s->list.prefs.style == FG_SWITCH_STYLE_PREVIEWS && s->list.entry_count) {
        s->images = calloc(s->list.entry_count, sizeof(*s->images));
        s->crops = calloc(s->list.entry_count, sizeof(*s->crops));
        if (s->images && s->crops) {
            s->image_count = s->list.entry_count;
            for (size_t e = 0; e < s->image_count; ++e) s->images[e] = fg_wl_snapshot_new(s->tree);
        }
    }
    s->shown = true;
    s->painted_w = s->painted_h = -1;
    s->box_shown = fg_switch_highlight_box(&s->layout, s->list.selected);
    refresh(s);
    s->appear = fg_motion_enabled() ? 0. : 1.;
    if (s->appear < 1.) {
        fg_glide_start(&s->appear_glide, 0., 0., 1., g_get_monotonic_time());
        s->appearing = true;
        fg_wl_request_frames(d);
    }
    draw(s);
}

static void show(struct Switcher *s) {
    if (s->shown) return;
    build_scene(s);
}

static int delay_passed(void *data) {
    struct Switcher *s = data;
    show(s);
    return 0;
}

/* Closes the switcher; with a window, focuses it. */
static void finish(struct Desktop *d, struct Window *chosen) {
    struct Switcher *s = d->switcher;
    if (!s) return;
    d->switcher = NULL;
    if (s->delay) wl_event_source_remove(s->delay);
    if (s->refresh) wl_event_source_remove(s->refresh);
    drop_scene(s);
    fg_switch_layout_free(&s->layout);
    fg_switch_free(&s->list);
    free(s);
    if (chosen && chosen->mapped && !d->locked) fg_wl_focus(d, chosen);
}

static void commit(struct Desktop *d) {
    struct Switcher *s = d->switcher;
    if (s) finish(d, fg_switch_chosen(&s->list));
}

void fg_wl_switcher_cancel(struct Desktop *d) {
    finish(d, NULL);
}

void fg_wl_switcher_open(struct Desktop *d, bool single_app, bool backwards, uint32_t mods) {
    if (d->locked || d->overview) return;
    if (d->switcher) {
        fg_wl_switcher_key(d, XKB_KEY_Tab, single_app ? FG_ACT_SWITCH_GROUP : FG_ACT_SWITCH_WINDOWS, backwards);
        return;
    }
    FgSwitchPrefs prefs;
    fg_switch_prefs_load(&prefs);
    size_t count = 0;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) if (switchable(w)) ++count;
    if (!count) return;
    FgSwitchWindow *windows = calloc(count, sizeof(FgSwitchWindow));
    if (!windows) return;
    size_t n = 0;
    wl_list_for_each(w, &d->views, link) {
        if (!switchable(w)) continue;
        FgRect g = fg_wl_geometry(w);
        windows[n++] = (FgSwitchWindow){.handle = w, .app_id = app_of(w), .profile = fg_wl_toplevel_profile(w),
                                         .title = title_of(w), .workspace = w->pip ? FG_WORKSPACE_ALL : w->workspace,
                                         .monitor = window_output(d, w), .minimized = w->minimized,
                                         .focused = w == d->focused, .opened = w->opened, .rect = g};
    }
    struct wlr_output *output = wlr_output_layout_output_at(d->layout, d->cursor->x, d->cursor->y);
    if (!output && d->focused) {
        FgRect g = fg_wl_geometry(d->focused);
        output = wlr_output_layout_output_at(d->layout, g.x + g.width / 2., g.y + g.height / 2.);
    }
    struct Switcher *s = calloc(1, sizeof(*s));
    if (!s) {
        free(windows);
        return;
    }
    bool listed = fg_switch_build(&s->list, &prefs, windows, n, d->ws.current, output ? output_index(d, output) : -1,
                                  single_app);
    free(windows);
    if (!listed) {
        fg_switch_free(&s->list);
        free(s);
        return;
    }
    fg_switch_select_initial(&s->list, backwards);
    s->desktop = d;
    s->output = output;
    s->mods = mods & ~WLR_MODIFIER_SHIFT;
    s->look = fg_switch_look();
    d->switcher = s;
    /* A shortcut without a modifier to hold just switches. */
    if (!s->mods) {
        commit(d);
        return;
    }
    struct wl_event_loop *loop = wl_display_get_event_loop(d->display);
    s->refresh = wl_event_loop_add_timer(loop, refresh, s);
    if (prefs.delay > 0) {
        s->delay = wl_event_loop_add_timer(loop, delay_passed, s);
        if (s->delay) wl_event_source_timer_update(s->delay, prefs.delay);
        else show(s);
    } else {
        show(s);
    }
}

void fg_wl_switcher_modifiers(struct Desktop *d, uint32_t mods) {
    struct Switcher *s = d->switcher;
    if (s && !(mods & s->mods)) commit(d);
}

/* The next entry of the same app as the selection (Alt+` in the windows list). */
static void step_same_app(FgSwitchList *l, int delta) {
    if (!l->entry_count) return;
    const FgSwitchWindow *now = fg_switch_face(l, l->selected);
    g_autofree char *key = fg_switch_app_key(now->app_id, now->profile, l->prefs.profiles_apart);
    long n = (long)l->entry_count;
    for (long k = 1; k < n; ++k) {
        size_t at = (size_t)((((long)l->selected + k * delta) % n + n) % n);
        const FgSwitchWindow *w = fg_switch_face(l, at);
        g_autofree char *other = fg_switch_app_key(w->app_id, w->profile, l->prefs.profiles_apart);
        if (strcmp(key, other) == 0) {
            l->selected = at;
            return;
        }
    }
}

static void rebuild(struct Switcher *s) {
    if (!s->shown) return;
    drop_scene(s);
    build_scene(s);
}

void fg_wl_switcher_key(struct Desktop *d, uint32_t sym, int action, bool shift) {
    struct Switcher *s = d->switcher;
    if (!s) return;
    FgSwitchList *l = &s->list;
    int delta = shift ? -1 : 1;
    if (action == FG_ACT_SWITCH_WINDOWS) {
        fg_switch_step(l, delta);
    } else if (action == FG_ACT_SWITCH_GROUP || sym == XKB_KEY_grave || sym == XKB_KEY_asciitilde) {
        if (l->prefs.group == FG_SWITCH_GROUP_APPS && l->expanded < 0 && !l->single_app) {
            if (fg_switch_expand(l)) rebuild(s);
        } else if (l->single_app || l->expanded >= 0) {
            fg_switch_step(l, delta);
        } else {
            step_same_app(l, delta);
        }
    } else {
        switch (sym) {
        case XKB_KEY_Escape: fg_wl_switcher_cancel(d); return;
        case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: commit(d); return;
        case XKB_KEY_Right: case XKB_KEY_Tab: fg_switch_step(l, 1); break;
        case XKB_KEY_Left: case XKB_KEY_ISO_Left_Tab: fg_switch_step(l, -1); break;
        case XKB_KEY_Home: l->selected = 0; break;
        case XKB_KEY_End: l->selected = l->entry_count ? l->entry_count - 1 : 0; break;
        case XKB_KEY_Down:
            if (fg_switch_expand(l)) rebuild(s);
            break;
        default: return;
        }
    }
    /* Keys pressed before the panel shows still move the selection; then it shows at once. */
    if (!s->shown && s->delay) {
        wl_event_source_remove(s->delay);
        s->delay = NULL;
        show(s);
        return;
    }
    selection_changed(s);
}

static bool panel_point(struct Switcher *s, double *x, double *y) {
    struct Desktop *d = s->desktop;
    *x = d->cursor->x - s->panel.x;
    *y = d->cursor->y - s->panel.y;
    return s->shown && *x >= 0 && *y >= 0 && *x < s->panel.width && *y < s->panel.height;
}

bool fg_wl_switcher_pointer(struct Desktop *d) {
    struct Switcher *s = d->switcher;
    double x, y;
    if (!s || !panel_point(s, &x, &y)) return false;
    long at = fg_switch_hit(&s->layout, x, y);
    if (at >= 0 && (size_t)at != s->list.selected) {
        s->list.selected = (size_t)at;
        selection_changed(s);
    }
    return true;
}

bool fg_wl_switcher_button(struct Desktop *d, bool pressed) {
    struct Switcher *s = d->switcher;
    if (!s) return false;
    double x, y;
    if (pressed && panel_point(s, &x, &y)) {
        long at = fg_switch_hit(&s->layout, x, y);
        if (at >= 0) {
            s->list.selected = (size_t)at;
            commit(d);
        }
    }
    return true;
}

void fg_wl_switcher_forget(struct Desktop *d, struct Window *gone) {
    struct Switcher *s = d->switcher;
    if (!s) return;
    if (!fg_switch_forget(&s->list, gone)) {
        fg_wl_switcher_cancel(d);
        return;
    }
    rebuild(s);
}

bool fg_wl_switcher_frame(struct Desktop *d, int64_t now) {
    struct Switcher *s = d->switcher;
    if (!s || !s->shown || (!s->appearing && !s->gliding)) return false;
    bool done;
    if (s->appearing) {
        s->appear = fg_glide_at(&s->appear_glide, now, &done);
        if (done) {
            s->appear = 1.;
            s->appearing = false;
        }
    }
    if (s->gliding) {
        double t = fg_glide_at(&s->box_glide, now, &done);
        s->box_shown = fg_wl_interpolate(s->box_from, s->box_to, t);
        if (done) {
            s->box_shown = s->box_to;
            s->gliding = false;
        }
    }
    draw(s);
    return s->appearing || s->gliding;
}
