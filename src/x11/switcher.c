/* The Alt+Tab window switcher on Xorg (see switcher.h). Everything is composed server-side with XRender
 * through cairo-xcb: the frosted panel and the captions are painted once, window previews are scaled copies
 * of their pixmaps, and each frame is put together in a 32-bit back buffer and copied to the window. */
#define _POSIX_C_SOURCE 200809L
#include "switcher.h"
#include "../core/gesture.h"
#include <X11/keysym.h>
#include <cairo-xcb.h>
#include <glib.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct FgX11Switcher {
    FgX11SwitcherHost host;
    FgSwitchList list;
    FgSwitchLayout layout;
    FgSwitchLook look;
    uint16_t mods;
    FgRect area, panel;  /* panel: in root coordinates, without the shadow */
    int margin;          /* the shadow's room around the panel; the window is that much larger */
    xcb_window_t window;
    xcb_pixmap_t back_pixmap;
    xcb_colormap_t colormap;
    xcb_visualtype_t *visual;
    cairo_surface_t *back, *base, *content;
    cairo_surface_t *under; /* without a compositor: the screen behind the window, painted first */
    FgX11Snapshot *snaps;
    cairo_surface_t **images; /* per entry: what to draw (own snapshot or borrowed) */
    int *sizes;               /* per entry: the image's width and height */
    size_t image_count;
    bool shown;
    guint delay, refresh, frame;
    double appear;
    FgGlide appear_glide;
    bool appearing;
    FgRect box_from, box_to, box_shown;
    FgGlide box_glide;
    bool gliding;
    size_t painted_selection;
};

static xcb_visualtype_t *argb_visual(xcb_screen_t *screen) {
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem; xcb_depth_next(&d)) {
        if (d.data->depth != 32) continue;
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) return v.data;
    }
    return NULL;
}

/* The screen in r, as an opaque image. */
static cairo_surface_t *read_screen(struct FgX11Switcher *s, FgRect r) {
    xcb_connection_t *c = s->host.connection;
    if (r.width < 1 || r.height < 1) return NULL;
    xcb_get_image_reply_t *img = xcb_get_image_reply(c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, s->host.root,
        (int16_t)r.x, (int16_t)r.y, (uint16_t)r.width, (uint16_t)r.height, UINT32_MAX), NULL);
    if (!img) return NULL;
    cairo_surface_t *out = NULL;
    int length = xcb_get_image_data_length(img);
    if (img->depth >= 24 && length >= r.width * r.height * 4) {
        out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, r.width, r.height);
        cairo_surface_flush(out);
        unsigned char *dst = cairo_image_surface_get_data(out);
        int stride = cairo_image_surface_get_stride(out);
        const uint32_t *src = (const uint32_t *)xcb_get_image_data(img);
        int src_stride = length / 4 / r.height;
        for (int y = 0; y < r.height; ++y) {
            uint32_t *row = (uint32_t *)(dst + (size_t)y * stride);
            for (int x = 0; x < r.width; ++x) row[x] = src[(size_t)y * src_stride + x] | 0xff000000u;
        }
        cairo_surface_mark_dirty(out);
    }
    free(img);
    return out;
}

/* What lies behind the panel now, read from the screen, for the frosted glass. */
static cairo_surface_t *read_behind(struct FgX11Switcher *s) {
    if (s->look == FG_SWITCH_CONTRAST_DARK || s->look == FG_SWITCH_CONTRAST_LIGHT) return NULL;
    cairo_surface_t *out = read_screen(s, s->panel);
    return out ? fg_switch_frost(out) : NULL;
}

static FgRect fitted(FgRect box, int w, int h) {
    double k = MIN((double)box.width / MAX(1, w), (double)box.height / MAX(1, h));
    int fw = MAX(1, (int)lround(w * k)), fh = MAX(1, (int)lround(h * k));
    return (FgRect){box.x + (box.width - fw) / 2, box.y + (box.height - fh) / 2, fw, fh};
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

/* Puts one frame together and shows it. */
static void draw(struct FgX11Switcher *s) {
    if (!s->shown) return;
    double a = CLAMP(s->appear, 0., 1.);
    /* A short rise as it fades in. */
    int rise = (int)lround((1. - a) * 8);
    cairo_t *cr = cairo_create(s->back);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (s->under) cairo_set_source_surface(cr, s->under, 0, 0);
    else cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    /* Everything fades in together; a group keeps the overlaps right while it does. */
    cairo_push_group(cr);
    cairo_set_source_surface(cr, s->base, 0, 0);
    cairo_paint(cr);
    cairo_translate(cr, s->margin, s->margin);
    fg_switch_paint_highlight(cr, s->box_shown, s->look);
    cairo_identity_matrix(cr);
    cairo_set_source_surface(cr, s->content, 0, 0);
    cairo_paint(cr);
    cairo_translate(cr, s->margin, s->margin);
    for (size_t e = 0; e < s->image_count && e < s->layout.count; ++e) {
        cairo_surface_t *image = s->images[e];
        if (!image) continue;
        const FgSwitchWindow *face = fg_switch_face(&s->list, e);
        int w = s->sizes[2 * e], h = s->sizes[2 * e + 1];
        FgRect r = fitted(s->layout.cells[e].preview, w, h);
        cairo_save(cr);
        rounded(cr, r.x, r.y, r.width, r.height, fg_switch_preview_radius());
        cairo_clip(cr);
        cairo_translate(cr, r.x, r.y);
        cairo_scale(cr, (double)r.width / MAX(1, w), (double)r.height / MAX(1, h));
        cairo_set_source_surface(cr, image, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint_with_alpha(cr, face->minimized ? .62 : 1.);
        cairo_restore(cr);
    }
    cairo_identity_matrix(cr);
    cairo_translate(cr, 0, rise);
    cairo_pop_group_to_source(cr);
    cairo_identity_matrix(cr);
    cairo_paint_with_alpha(cr, a);
    cairo_destroy(cr);
    cairo_surface_flush(s->back);
    xcb_connection_t *c = s->host.connection;
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, s->window, 0, NULL);
    int w = s->layout.width + 2 * s->margin, h = s->layout.height + 2 * s->margin;
    xcb_copy_area(c, s->back_pixmap, s->window, gc, 0, 0, 0, 0, (uint16_t)w, (uint16_t)h);
    xcb_free_gc(c, gc);
    xcb_flush(c);
}

static void paint_content(struct FgX11Switcher *s) {
    int w = s->layout.width + 2 * s->margin, h = s->layout.height + 2 * s->margin;
    if (s->content) cairo_surface_destroy(s->content);
    s->content = cairo_surface_create_similar(s->back, CAIRO_CONTENT_COLOR_ALPHA, w, h);
    cairo_t *cr = cairo_create(s->content);
    cairo_translate(cr, s->margin, s->margin);
    fg_switch_paint_content(cr, &s->list, &s->layout, s->look, 1., NULL, NULL);
    cairo_destroy(cr);
    s->painted_selection = s->list.selected;
}

static void capture(struct FgX11Switcher *s) {
    for (size_t e = 0; e < s->image_count; ++e) {
        const FgSwitchWindow *face = fg_switch_face(&s->list, e);
        s->images[e] = face ? s->host.preview(s->host.data, face->handle, &s->snaps[e], &s->sizes[2 * e],
                                              &s->sizes[2 * e + 1]) : NULL;
    }
}

static gboolean refresh_previews(gpointer data) {
    struct FgX11Switcher *s = data;
    capture(s);
    draw(s);
    return G_SOURCE_CONTINUE;
}

static gboolean next_frame(gpointer data) {
    struct FgX11Switcher *s = data;
    int64_t now = g_get_monotonic_time();
    bool done;
    if (s->appearing) {
        s->appear = fg_glide_at(&s->appear_glide, now, &done);
        if (done) s->appear = 1., s->appearing = false;
    }
    if (s->gliding) {
        double t = fg_glide_at(&s->box_glide, now, &done);
        FgRect a = s->box_from, b = s->box_to;
        s->box_shown = (FgRect){(int)lround(a.x + (b.x - a.x) * t), (int)lround(a.y + (b.y - a.y) * t),
                                (int)lround(a.width + (b.width - a.width) * t),
                                (int)lround(a.height + (b.height - a.height) * t)};
        if (done) s->box_shown = b, s->gliding = false;
    }
    draw(s);
    if (s->appearing || s->gliding) return G_SOURCE_CONTINUE;
    s->frame = 0;
    return G_SOURCE_REMOVE;
}

static void animate(struct FgX11Switcher *s) {
    if (!s->frame) s->frame = g_timeout_add(16, next_frame, s);
}

static void drop_window(struct FgX11Switcher *s) {
    xcb_connection_t *c = s->host.connection;
    if (s->refresh) g_source_remove(s->refresh);
    if (s->frame) g_source_remove(s->frame);
    s->refresh = s->frame = 0;
    for (size_t e = 0; e < s->image_count; ++e) fg_x11_drop_snapshot(s->host.renderer, &s->snaps[e]);
    free(s->snaps);
    free(s->images);
    free(s->sizes);
    s->snaps = NULL;
    s->images = NULL;
    s->sizes = NULL;
    s->image_count = 0;
    if (s->content) cairo_surface_destroy(s->content);
    if (s->base) cairo_surface_destroy(s->base);
    if (s->under) cairo_surface_destroy(s->under);
    if (s->back) cairo_surface_destroy(s->back);
    s->content = s->base = s->under = s->back = NULL;
    if (s->back_pixmap) xcb_free_pixmap(c, s->back_pixmap);
    if (s->window) xcb_destroy_window(c, s->window);
    if (s->colormap) xcb_free_colormap(c, s->colormap);
    s->back_pixmap = s->window = s->colormap = 0;
    s->shown = false;
}

static void show(struct FgX11Switcher *s) {
    if (s->shown) return;
    xcb_connection_t *c = s->host.connection;
    xcb_screen_t *screen = s->host.renderer->screen;
    s->visual = argb_visual(screen);
    if (!s->visual) return;
    int margin = CLAMP(MIN(s->area.width, s->area.height) / 18, 24, 64);
    fg_switch_layout_free(&s->layout);
    fg_switch_layout(&s->layout, &s->list, s->area.width - 2 * margin, s->area.height - 2 * margin);
    s->panel = (FgRect){s->area.x + (s->area.width - s->layout.width) / 2,
                        s->area.y + (s->area.height - s->layout.height) / 2, s->layout.width, s->layout.height};
    s->margin = fg_switch_shadow_margin();
    int w = s->layout.width + 2 * s->margin, h = s->layout.height + 2 * s->margin;
    cairo_surface_t *frost = read_behind(s);
    /* With no compositor to blend the window, it carries the screen behind it, so its corners and its
     * shadow still look see-through. */
    cairo_surface_t *under = s->host.composited ? NULL
        : read_screen(s, (FgRect){s->panel.x - s->margin, s->panel.y - s->margin, w, h});
    s->colormap = xcb_generate_id(c);
    xcb_create_colormap(c, XCB_COLORMAP_ALLOC_NONE, s->colormap, s->host.root, s->visual->visual_id);
    s->window = xcb_generate_id(c);
    uint32_t values[] = {0, 0, 1,
                         XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_POINTER_MOTION,
                         s->colormap};
    xcb_create_window(c, 32, s->window, s->host.root, (int16_t)(s->panel.x - s->margin), (int16_t)(s->panel.y - s->margin),
                      (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->visual->visual_id,
                      XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK |
                          XCB_CW_COLORMAP,
                      values);
    static const char name[] = "Stillo Window Switcher";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof name - 1, name);
    s->back_pixmap = xcb_generate_id(c);
    xcb_create_pixmap(c, 32, s->back_pixmap, s->window, (uint16_t)w, (uint16_t)h);
    s->back = cairo_xcb_surface_create(c, s->back_pixmap, s->visual, w, h);
    s->base = cairo_surface_create_similar(s->back, CAIRO_CONTENT_COLOR_ALPHA, w, h);
    if (under) {
        s->under = cairo_surface_create_similar(s->back, CAIRO_CONTENT_COLOR_ALPHA, w, h);
        cairo_t *u = cairo_create(s->under);
        cairo_set_source_surface(u, under, 0, 0);
        cairo_set_operator(u, CAIRO_OPERATOR_SOURCE);
        cairo_paint(u);
        cairo_destroy(u);
        cairo_surface_destroy(under);
    }
    cairo_t *cr = cairo_create(s->base);
    fg_switch_paint_shadow(cr, &s->layout, s->look);
    cairo_translate(cr, s->margin, s->margin);
    fg_switch_paint_panel(cr, &s->layout, s->look, frost);
    cairo_destroy(cr);
    if (frost) cairo_surface_destroy(frost);
    paint_content(s);
    if (s->list.prefs.style == FG_SWITCH_STYLE_PREVIEWS && s->list.entry_count) {
        s->snaps = calloc(s->list.entry_count, sizeof(FgX11Snapshot));
        s->images = calloc(s->list.entry_count, sizeof(cairo_surface_t *));
        s->sizes = calloc(2 * s->list.entry_count, sizeof(int));
        if (s->snaps && s->images && s->sizes) s->image_count = s->list.entry_count;
        capture(s);
        s->refresh = g_timeout_add(250, refresh_previews, s);
    }
    s->shown = true;
    s->box_shown = fg_switch_highlight_box(&s->layout, s->list.selected);
    s->appear = fg_motion_enabled() ? 0. : 1.;
    if (s->appear < 1.) {
        fg_glide_start(&s->appear_glide, 0., 0., 1., g_get_monotonic_time());
        s->appearing = true;
        animate(s);
    }
    xcb_map_window(c, s->window);
    draw(s);
}

static gboolean delay_passed(gpointer data) {
    struct FgX11Switcher *s = data;
    s->delay = 0;
    show(s);
    xcb_flush(s->host.connection);
    return G_SOURCE_REMOVE;
}

void fg_x11_switcher_close(struct FgX11Switcher *s, bool choose, uint32_t time) {
    if (!s) return;
    if (s->delay) g_source_remove(s->delay);
    drop_window(s);
    if (s->host.closed) s->host.closed(s->host.data);
    xcb_ungrab_keyboard(s->host.connection, time ? time : XCB_CURRENT_TIME);
    void *chosen = choose ? fg_switch_chosen(&s->list) : NULL;
    FgX11SwitcherHost host = s->host;
    fg_switch_layout_free(&s->layout);
    fg_switch_free(&s->list);
    free(s);
    if (chosen) host.choose(host.data, chosen, time);
    xcb_flush(host.connection);
}

static bool modifiers_held(struct FgX11Switcher *s) {
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(s->host.connection,
        xcb_query_pointer(s->host.connection, s->host.root), NULL);
    bool held = p && (p->mask & s->mods);
    free(p);
    return held;
}

FgX11Switcher *fg_x11_switcher_open(const FgX11SwitcherHost *host, FgSwitchList *list, FgRect area, uint16_t mods,
                                    uint32_t time) {
    struct FgX11Switcher *s = calloc(1, sizeof(*s));
    if (!s) {
        fg_switch_free(list);
        return NULL;
    }
    s->host = *host;
    s->list = *list;
    memset(list, 0, sizeof(*list));
    s->area = area;
    s->mods = mods & ~XCB_MOD_MASK_SHIFT;
    s->look = fg_switch_look();
    xcb_connection_t *c = host->connection;
    bool grabbed = false;
    if (s->mods) {
        xcb_grab_keyboard_reply_t *g = xcb_grab_keyboard_reply(c, xcb_grab_keyboard(c, false, host->root,
            time ? time : XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), NULL);
        grabbed = g && g->status == XCB_GRAB_STATUS_SUCCESS;
        free(g);
    }
    /* Without a grab, or with the modifiers already let go, it is a quick switch. */
    if (!grabbed || !modifiers_held(s)) {
        fg_x11_switcher_close(s, true, time);
        return NULL;
    }
    if (s->list.prefs.delay > 0) s->delay = g_timeout_add((guint)s->list.prefs.delay, delay_passed, s);
    else show(s);
    xcb_flush(c);
    return s;
}

static void selection_changed(struct FgX11Switcher *s) {
    if (!s->shown) {
        if (s->delay) {
            g_source_remove(s->delay);
            s->delay = 0;
        }
        show(s);
        return;
    }
    s->box_from = s->box_shown;
    s->box_to = fg_switch_highlight_box(&s->layout, s->list.selected);
    if (s->list.prefs.style == FG_SWITCH_STYLE_ICONS && s->painted_selection != s->list.selected) paint_content(s);
    if (fg_motion_enabled()) {
        fg_glide_start(&s->box_glide, 0., 0., 1., g_get_monotonic_time());
        s->gliding = true;
        animate(s);
    } else {
        s->box_shown = s->box_to;
    }
    draw(s);
}

static void rebuild(struct FgX11Switcher *s) {
    if (!s->shown) return;
    drop_window(s);
    show(s);
}

static void step_same_app(FgSwitchList *l, int delta) {
    const FgSwitchWindow *now = fg_switch_face(l, l->selected);
    if (!now) return;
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

/* The modifier bit a modifier key sets, as the default keymaps assign them. */
static uint16_t modifier_of(xcb_keysym_t sym) {
    switch (sym) {
    case XK_Alt_L: case XK_Alt_R: case XK_Meta_L: case XK_Meta_R: return XCB_MOD_MASK_1;
    case XK_Super_L: case XK_Super_R: case XK_Hyper_L: case XK_Hyper_R: return XCB_MOD_MASK_4;
    case XK_Control_L: case XK_Control_R: return XCB_MOD_MASK_CONTROL;
    case XK_Shift_L: case XK_Shift_R: return XCB_MOD_MASK_SHIFT;
    case XK_ISO_Level3_Shift: return XCB_MOD_MASK_5;
    default: return 0;
    }
}

static bool key_press(struct FgX11Switcher *s, xcb_keysym_t sym, int action, bool shift, uint32_t time, bool *closed) {
    FgSwitchList *l = &s->list;
    int delta = shift ? -1 : 1;
    if (action == FG_ACT_SWITCH_WINDOWS) {
        fg_switch_step(l, delta);
    } else if (action == FG_ACT_SWITCH_GROUP || sym == XK_grave || sym == XK_asciitilde) {
        if (l->prefs.group == FG_SWITCH_GROUP_APPS && l->expanded < 0 && !l->single_app) {
            if (fg_switch_expand(l)) rebuild(s);
        } else if (l->single_app || l->expanded >= 0) {
            fg_switch_step(l, delta);
        } else {
            step_same_app(l, delta);
        }
    } else {
        switch (sym) {
        case XK_Escape: fg_x11_switcher_close(s, false, time); *closed = true; return true;
        case XK_Return: case XK_KP_Enter: case XK_space: fg_x11_switcher_close(s, true, time); *closed = true; return true;
        case XK_Right: case XK_Tab: fg_switch_step(l, 1); break;
        case XK_Left: case XK_ISO_Left_Tab: fg_switch_step(l, -1); break;
        case XK_Home: l->selected = 0; break;
        case XK_End: l->selected = l->entry_count ? l->entry_count - 1 : 0; break;
        case XK_Down:
            if (fg_switch_expand(l)) rebuild(s);
            break;
        default: return true;
        }
    }
    selection_changed(s);
    return true;
}

bool fg_x11_switcher_event(struct FgX11Switcher *s, const xcb_generic_event_t *event, xcb_keysym_t sym, int action,
                           bool *closed) {
    *closed = false;
    unsigned type = event->response_type & 0x7f;
    switch (type) {
    case XCB_KEY_PRESS: {
        const xcb_key_press_event_t *e = (const void *)event;
        return key_press(s, sym, action, e->state & XCB_MOD_MASK_SHIFT, e->time, closed);
    }
    case XCB_KEY_RELEASE: {
        const xcb_key_release_event_t *e = (const void *)event;
        /* state is from before the release: the key's own bit is still in it. */
        uint16_t bit = modifier_of(sym);
        if ((bit & s->mods) && !((e->state & ~bit) & s->mods)) {
            fg_x11_switcher_close(s, true, e->time);
            *closed = true;
        }
        return true;
    }
    case XCB_MOTION_NOTIFY: {
        const xcb_motion_notify_event_t *e = (const void *)event;
        if (e->event != s->window || !s->shown) return false;
        long at = fg_switch_hit(&s->layout, e->event_x - s->margin, e->event_y - s->margin);
        if (at >= 0 && (size_t)at != s->list.selected) {
            s->list.selected = (size_t)at;
            selection_changed(s);
        }
        return true;
    }
    case XCB_BUTTON_PRESS: {
        const xcb_button_press_event_t *e = (const void *)event;
        if (e->event != s->window || !s->shown) return false;
        long at = fg_switch_hit(&s->layout, e->event_x - s->margin, e->event_y - s->margin);
        if (at >= 0) {
            s->list.selected = (size_t)at;
            fg_x11_switcher_close(s, true, e->time);
            *closed = true;
        }
        return true;
    }
    case XCB_EXPOSE: {
        const xcb_expose_event_t *e = (const void *)event;
        if (e->window != s->window) return false;
        if (e->count == 0) draw(s);
        return true;
    }
    default: return false;
    }
}

void fg_x11_switcher_forget(FgX11Switcher **sp, void *window) {
    struct FgX11Switcher *s = *sp;
    if (!s) return;
    /* The snapshots name entries by position, so they are dropped and taken again. */
    bool shown = s->shown;
    if (shown) drop_window(s);
    if (!fg_switch_forget(&s->list, window)) {
        fg_x11_switcher_close(s, false, XCB_CURRENT_TIME);
        *sp = NULL;
        return;
    }
    if (shown) show(s);
}
