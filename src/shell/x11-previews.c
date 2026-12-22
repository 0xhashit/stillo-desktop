#include "shell.h"

#include <X11/Xatom.h>
#include <X11/extensions/Xcomposite.h>
#include <cairo-xlib.h>
#include <math.h>
#include <gdk/gdkx.h>
#include <string.h>

enum { WORKSPACES_MAX = 9 }; /* as FG_WORKSPACES_MAX in src/core/stillo.h and the workspace-count range */

/* XIDs belong to other processes and may disappear between any two requests. */
struct Overview {
    GdkDisplay *display;
    Display *x;
    Window root;
    Atom list, type, desktop, dock, state, skip, name, utf8, activate, hidden, saved, icon;
    Atom wm_desktop, current_desktop, desktops, close, to_monitor;
    gboolean can_capture;
    GtkWidget *row, *strip;
    unsigned current, count, listed_current, listed_count;
    int lane_width, lane_height;
    GdkMonitor *monitor; /* only the windows on this monitor, or every window when NULL */
    int scale;           /* X pixels per GDK unit */
    int title_size, icon_size; /* captions, from Settings > Multitasking > Overview */
    unsigned listed_anywhere;
    GtkWidget *lane;     /* the scrolled previews: a window from another monitor can be dropped on it */
    GHashTable *buttons;
    guint timer, ticks;
};
struct Tile {
    struct Overview *overview;
    GdkDisplay *display;
    Display *x;
    Window window;
    GtkWidget *picture, *name, *button, *status, *caption;
    GdkPixbuf *icon;
    gboolean minimized, redirected;
    Pixmap pixmap;
    cairo_surface_t *source;
    int width, height;
    int image_x, image_y;    /* where the window picture starts inside the preview's drawing */
    gboolean close_hover;    /* the pointer is on the close button */
};

static unsigned char *read_property(struct Overview *o, Window w, Atom property, Atom requested,
                                    long limit, int format, unsigned long *count)
{
    Atom actual = None;
    int bits = 0;
    unsigned long after = 0;
    unsigned char *data = NULL;
    *count = 0;
    if (XGetWindowProperty(o->x, w, property, 0, limit, False, requested, &actual, &bits,
                           count, &after, &data) != Success || actual != requested || bits != format) {
        if (data) XFree(data);
        *count = 0;
        return NULL;
    }
    return data;
}

static gboolean property_has(struct Overview *o, Window w, Atom property, Atom a, Atom b)
{
    unsigned long count;
    Atom *list = (Atom *)read_property(o, w, property, XA_ATOM, 64, 32, &count);
    gboolean found = FALSE;
    for (unsigned long i = 0; i < count; ++i)
        if (list[i] == a || list[i] == b) { found = TRUE; break; }
    if (list) XFree(list);
    return found;
}

static void drop_source(struct Tile *tile)
{
    if (tile->source) cairo_surface_destroy(tile->source);
    tile->source = NULL;
    if (tile->pixmap) XFreePixmap(tile->x, tile->pixmap);
    tile->pixmap = None;
}

static void free_tile(gpointer data)
{
    struct Tile *tile = data;
    drop_source(tile);
    if (tile->redirected) {
        gdk_x11_display_error_trap_push(tile->display);
        XCompositeUnredirectWindow(tile->x, tile->window, CompositeRedirectAutomatic);
        gdk_x11_display_error_trap_pop_ignored(tile->display);
    }
    g_clear_object(&tile->icon);
    g_free(tile);
}

static GdkPixbuf *window_icon(struct Overview *o, Window window)
{
    const unsigned long wanted = MAX(48, o->icon_size * o->scale);
    unsigned long count;
    unsigned long *v = (unsigned long *)read_property(o, window, o->icon, XA_CARDINAL, 262144, 32, &count);
    unsigned long best = 0, pos = 0, score = G_MAXULONG;
    while (v && pos + 2 <= count) {
        unsigned long w = v[pos], h = v[pos+1];
        if (!w || !h || w > 1024 || h > 1024 || w*h > count-pos-2) break;
        unsigned long distance = w > wanted ? w-wanted : wanted-w;
        if (distance < score) { best = pos; score = distance; }
        pos += 2 + w*h;
    }
    GdkPixbuf *icon = NULL;
    if (score != G_MAXULONG) {
        int w = v[best], h = v[best+1];
        icon = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
        guint8 *pixels = gdk_pixbuf_get_pixels(icon);
        for (int i = 0; i < w*h; i++) {
            unsigned long argb = v[best+2+i];
            pixels[4*i] = argb >> 16; pixels[4*i+1] = argb >> 8;
            pixels[4*i+2] = argb; pixels[4*i+3] = argb >> 24;
        }
    }
    if (v) XFree(v);
    if (!icon) {
        XClassHint hint = {0};
        if (XGetClassHint(o->x, window, &hint)) {
            if (hint.res_name)
                icon = gtk_icon_theme_load_icon(gtk_icon_theme_get_default(), hint.res_name, (int)wanted, 0, NULL);
            if (hint.res_name) XFree(hint.res_name);
            if (hint.res_class) XFree(hint.res_class);
        }
    }
    if (!icon) icon = gtk_icon_theme_load_icon(gtk_icon_theme_get_default(), "application-x-executable", (int)wanted, 0, NULL);
    return icon;
}

static void rounded(cairo_t *cr, int w, int h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, w-r, r, r, -G_PI_2, 0);
    cairo_arc(cr, w-r, h-r, r, 0, G_PI_2);
    cairo_arc(cr, r, h-r, r, G_PI_2, G_PI);
    cairo_arc(cr, r, r, r, G_PI, 3*G_PI_2);
    cairo_close_path(cr);
}

/* Room around a preview's picture for its soft shadow and the focus ring. */
enum { SHADE = 16, RADIUS = 10 };
/* The close button on a marked preview's top-left corner, as on Wayland (src/wayland/overview.c). */
enum { CLOSE = 26, CLOSE_INSET = 5, CLOSE_HIT = 17 };

/* A soft drop shadow without a blur: stacked rounded rectangles with falling opacity. */
static void soft_shadow(cairo_t *cr, double x, double y, double w, double h, double r)
{
    for (int i = SHADE - 2; i >= 1; i -= 1) {
        double grow = i;
        cairo_new_path(cr);
        cairo_save(cr);
        cairo_translate(cr, x - grow / 2, y - grow / 2 + 5);
        rounded(cr, (int)(w + grow), (int)(h + grow), r + grow / 2);
        cairo_restore(cr);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.035);
        cairo_fill(cr);
    }
}

static cairo_surface_t *saved_picture(struct Tile *tile, int *width, int *height)
{
    struct Overview *o = tile->overview;
    unsigned long count;
    Pixmap *value = (Pixmap *)read_property(o, tile->window, o->saved, XA_PIXMAP, 1, 32, &count);
    Pixmap id = count == 1 ? value[0] : None;
    if (value) XFree(value);
    if (!id) return NULL;
    Window root;
    int x, y;
    unsigned int w, h, border, depth;
    int screen = DefaultScreen(o->x);
    if (!XGetGeometry(o->x, id, &root, &x, &y, &w, &h, &border, &depth) ||
        !w || !h || w > 2048 || h > 2048 || depth != (unsigned)DefaultDepth(o->x, screen)) return NULL;
    *width = w;
    *height = h;
    return cairo_xlib_surface_create(o->x, id, DefaultVisual(o->x, screen), w, h);
}

static gboolean draw_tile(GtkWidget *widget, cairo_t *cr, gpointer data)
{
    struct Tile *tile = data;
    struct Overview *o = tile->overview;
    XWindowAttributes attributes;
    int full_w = gtk_widget_get_allocated_width(widget), full_h = gtk_widget_get_allocated_height(widget);
    int w = full_w - 2 * SHADE, h = full_h - 2 * SHADE;
    if (w < 1 || h < 1) return FALSE;
    gboolean dark;
    g_object_get(gtk_widget_get_settings(widget), "gtk-application-prefer-dark-theme", &dark, NULL);
    GtkStateFlags state = gtk_widget_get_state_flags(tile->button);
    gboolean marked = (state & (GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_FOCUSED)) != 0;
    soft_shadow(cr, SHADE, SHADE, w, h, RADIUS);
    if (marked) {
        GdkRGBA accent = {0.04, 0.52, 1.0, 1.0};
        gtk_style_context_lookup_color(gtk_widget_get_style_context(widget), "stillo_accent", &accent);
        cairo_save(cr);
        cairo_translate(cr, SHADE - 6, SHADE - 6);
        cairo_new_path(cr);
        cairo_translate(cr, 1.5, 1.5);
        rounded(cr, w + 9, h + 9, RADIUS + 4.5);
        cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
    cairo_save(cr);
    cairo_translate(cr, SHADE, SHADE);
    cairo_new_path(cr);
    rounded(cr, w, h, MIN(RADIUS, MIN(w,h)/2));
    cairo_clip(cr);
    tile->image_x = SHADE;
    tile->image_y = SHADE;
    if (dark) cairo_set_source_rgb(cr, 0.11, 0.11, 0.12);
    else cairo_set_source_rgb(cr, 0.85, 0.85, 0.87);
    cairo_paint(cr);
    gdk_x11_display_error_trap_push(o->display);
    Status exists = XGetWindowAttributes(o->x, tile->window, &attributes);
    int src_w = 0, src_h = 0;
    cairo_surface_t *saved = NULL;
    if (exists && tile->minimized) {
        drop_source(tile);
        saved = saved_picture(tile, &src_w, &src_h);
    } else if (exists && o->can_capture && attributes.map_state == IsViewable) {
        if (!tile->source || tile->width != attributes.width || tile->height != attributes.height) {
            drop_source(tile);
            gdk_x11_display_error_trap_push(o->display);
            Pixmap pixmap = XCompositeNameWindowPixmap(o->x, tile->window);
            int err = gdk_x11_display_error_trap_pop(o->display);
            if (err && !tile->redirected) {
                /* Without a desktop compositor, retain only this visible client's pixels
                 * for the lifetime of its overview tile. */
                gdk_x11_display_error_trap_push(o->display);
                XCompositeRedirectWindow(o->x, tile->window, CompositeRedirectAutomatic);
                tile->redirected = gdk_x11_display_error_trap_pop(o->display) == 0;
                if (tile->redirected) {
                    gdk_x11_display_error_trap_push(o->display);
                    pixmap = XCompositeNameWindowPixmap(o->x, tile->window);
                    err = gdk_x11_display_error_trap_pop(o->display);
                }
            }
            if (!err && pixmap != None) {
                tile->pixmap = pixmap;
                tile->width = attributes.width;
                tile->height = attributes.height;
                tile->source = cairo_xlib_surface_create(o->x, pixmap, attributes.visual, tile->width, tile->height);
            }
        }
        src_w = tile->width;
        src_h = tile->height;
    }
    cairo_surface_t *source = saved ? saved : tile->source;
    if (source && src_w > 0 && src_h > 0) {
        /* Scale on the X server so a 4K pixmap never crosses X11 at its original size. */
        cairo_surface_mark_dirty(source);
        double scale = MIN((double)w / src_w, (double)h / src_h);
        int pw = MAX(1,(int)(src_w*scale)), ph = MAX(1,(int)(src_h*scale));
        cairo_surface_t *scaled = cairo_surface_create_similar(source, CAIRO_CONTENT_COLOR, pw, ph);
        cairo_t *target = cairo_create(scaled);
        cairo_scale(target, scale, scale);
        cairo_set_source_surface(target, source, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(target), CAIRO_FILTER_BILINEAR);
        cairo_paint(target);
        cairo_destroy(target);
        cairo_set_source_surface(cr, scaled, (w-pw)/2, (h-ph)/2);
        tile->image_x = SHADE + (w - pw) / 2;
        tile->image_y = SHADE + (h - ph) / 2;
        cairo_paint(cr);
        cairo_surface_destroy(scaled);
    } else if (tile->icon) {
        int iw = gdk_pixbuf_get_width(tile->icon), ih = gdk_pixbuf_get_height(tile->icon);
        double scale = MIN(1., 48. / MAX(iw, ih));
        cairo_translate(cr, (w-iw*scale)/2, (h-ih*scale)/2);
        cairo_scale(cr, scale, scale);
        gdk_cairo_set_source_pixbuf(cr, tile->icon, 0, 0);
        cairo_paint(cr);
    }
    if (saved) cairo_surface_destroy(saved);
    gdk_x11_display_error_trap_pop_ignored(o->display);
    cairo_restore(cr);
    if (marked) {
        /* The close button: a round disc with the title bar's cross; blue while the pointer is on it. */
        GdkRGBA accent = {0.04, 0.52, 1.0, 1.0};
        gtk_style_context_lookup_color(gtk_widget_get_style_context(widget), "stillo_accent", &accent);
        double cx = tile->image_x + CLOSE_INSET, cy = tile->image_y + CLOSE_INSET, r = CLOSE / 2. - 1;
        cairo_new_path(cr);
        cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
        if (tile->close_hover) cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        else if (dark) cairo_set_source_rgba(cr, 0.118, 0.118, 0.125, 0.92);
        else cairo_set_source_rgba(cr, 1, 1, 1, 0.94);
        cairo_fill_preserve(cr);
        if (tile->close_hover) cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        else if (dark) cairo_set_source_rgba(cr, 1, 1, 1, 0.12);
        else cairo_set_source_rgba(cr, 0, 0, 0, 0.10);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        double arm = CLOSE * 0.17;
        cairo_move_to(cr, cx - arm, cy - arm);
        cairo_line_to(cr, cx + arm, cy + arm);
        cairo_move_to(cr, cx + arm, cy - arm);
        cairo_line_to(cr, cx - arm, cy + arm);
        if (tile->close_hover || dark) cairo_set_source_rgb(cr, 1, 1, 1);
        else cairo_set_source_rgb(cr, 0.114, 0.114, 0.122);
        cairo_set_line_width(cr, 1.75);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
    }
    return TRUE;
}

static void send_root_message(struct Overview *o, Window window, Atom type, long a, long b);

/* Whether a point on the preview button lies on its close button. */
static gboolean on_close(struct Tile *tile, double x, double y)
{
    int px = 0, py = 0;
    if (!gtk_widget_translate_coordinates(tile->button, tile->picture, (int)x, (int)y, &px, &py)) return FALSE;
    return hypot(px - (tile->image_x + CLOSE_INSET), py - (tile->image_y + CLOSE_INSET)) <= CLOSE_HIT;
}

static gboolean tile_motion(GtkWidget *button, GdkEventMotion *event, gpointer data)
{
    (void)button;
    struct Tile *tile = data;
    gboolean hover = on_close(tile, event->x, event->y);
    if (hover != tile->close_hover) {
        tile->close_hover = hover;
        gtk_widget_queue_draw(tile->picture);
    }
    return FALSE;
}

static gboolean tile_leave(GtkWidget *button, GdkEventCrossing *event, gpointer data)
{
    (void)button; (void)event;
    struct Tile *tile = data;
    if (tile->close_hover) {
        tile->close_hover = FALSE;
        gtk_widget_queue_draw(tile->picture);
    }
    return FALSE;
}

/* A window asked to close may ask back first (unsaved changes): if it is still there after a moment, the
 * overview steps aside and shows it. */
struct Closing {
    GdkDisplay *display;
    Window window;
};

static gboolean closed_check(gpointer data)
{
    struct Closing *c = data;
    Display *x = gdk_x11_display_get_xdisplay(c->display);
    XWindowAttributes attributes;
    gdk_x11_display_error_trap_push(c->display);
    gboolean there = XGetWindowAttributes(x, c->window, &attributes) && attributes.map_state == IsViewable;
    if (there) {
        XEvent event = {0};
        event.xclient = (XClientMessageEvent){.type = ClientMessage, .display = x, .window = c->window,
            .message_type = XInternAtom(x, "_NET_ACTIVE_WINDOW", False), .format = 32,
            .data.l = {2, CurrentTime, 0, 0, 0}};
        XSendEvent(x, DefaultRootWindow(x), False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
        XFlush(x);
    }
    gdk_x11_display_error_trap_pop_ignored(c->display);
    if (there) fg_launcher_close();
    return G_SOURCE_REMOVE;
}

static void close_from_preview(struct Tile *tile)
{
    struct Overview *o = tile->overview;
    send_root_message(o, tile->window, o->close, gtk_get_current_event_time(), 2);
    struct Closing *c = g_new(struct Closing, 1);
    *c = (struct Closing){o->display, tile->window};
    g_timeout_add_full(G_PRIORITY_DEFAULT, 700, closed_check, c, g_free);
    tile->close_hover = FALSE;
    gtk_widget_set_sensitive(tile->button, FALSE);
}

static void activate_window(GtkButton *button, gpointer data)
{
    (void)button;
    struct Tile *tile = data;
    struct Overview *o = tile->overview;
    XEvent event = {0};
    event.xclient = (XClientMessageEvent){.type = ClientMessage, .display = o->x,
        .window = tile->window, .message_type = o->activate, .format = 32,
        .data.l = {2, gtk_get_current_event_time(), 0, 0, 0}};
    XSendEvent(o->x, o->root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(o->x);
    fg_launcher_close();
}

static void title(struct Tile *tile)
{
    struct Overview *o = tile->overview;
    unsigned long count;
    unsigned char *text = read_property(o, tile->window, o->name, o->utf8, 128, 8, &count);
    char *label = NULL;
    if (count) label = g_utf8_make_valid((const char *)text, count);
    if (text) XFree(text);
    if (!label) {
        text = read_property(o, tile->window, XA_WM_NAME, XA_STRING, 128, 8, &count);
        if (count) label = g_convert((const char *)text, count, "UTF-8", "ISO-8859-1", NULL, NULL, NULL);
        if (text) XFree(text);
    }
    const char *name = label && *label ? label : "Application";
    if (g_strcmp0(gtk_label_get_text(GTK_LABEL(tile->name)), name) != 0)
        gtk_label_set_text(GTK_LABEL(tile->name), name);
    atk_object_set_name(gtk_widget_get_accessible(tile->button), name);
    tile->minimized = property_has(o, tile->window, o->state, o->hidden, o->hidden);
    gtk_widget_set_visible(tile->status, tile->minimized);
    g_free(label);
}

static gboolean tile_menu(GtkWidget *button, GdkEventButton *event, gpointer data);

/* ---- Dragging a preview onto a desktop thumbnail, the "+" or another monitor's overview ---- */

/* What a drag carries inside the shell: the X window and the monitor whose overview it came from. */
struct Carried {
    Window window;
    GdkMonitor *monitor;
};

static const GtkTargetEntry carried_target = {"application/x-stillo-window", GTK_TARGET_SAME_APP, 0};

static void drag_begin(GtkWidget *button, GdkDragContext *context, gpointer data)
{
    struct Tile *tile = data;
    /* The preview itself rides under the pointer, at about two thirds of its size. */
    int w = gtk_widget_get_allocated_width(tile->picture), h = gtk_widget_get_allocated_height(tile->picture);
    int scale = gtk_widget_get_scale_factor(button);
    if (w < 1 || h < 1) return;
    double k = 0.66;
    cairo_surface_t *icon = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)(w * k * scale), (int)(h * k * scale));
    cairo_surface_set_device_scale(icon, scale, scale);
    cairo_t *cr = cairo_create(icon);
    cairo_scale(cr, k, k);
    gtk_widget_draw(tile->picture, cr);
    cairo_destroy(cr);
    cairo_surface_set_device_offset(icon, -w * k * scale / 2, -h * k * scale / 2);
    gtk_drag_set_icon_surface(context, icon);
    cairo_surface_destroy(icon);
    gtk_widget_set_opacity(button, 0.35);
}

static void drag_end(GtkWidget *button, GdkDragContext *context, gpointer data)
{
    (void)context; (void)data;
    gtk_widget_set_opacity(button, 1);
}

static void drag_data_get(GtkWidget *button, GdkDragContext *context, GtkSelectionData *selection, guint info,
                          guint time, gpointer data)
{
    (void)button; (void)context; (void)info; (void)time;
    struct Tile *tile = data;
    struct Carried carried = {tile->window, tile->overview->monitor};
    gtk_selection_data_set(selection, gtk_selection_data_get_target(selection), 8, (const guchar *)&carried,
                           sizeof(carried));
}

static gboolean read_carried(GtkSelectionData *selection, struct Carried *carried)
{
    if (gtk_selection_data_get_length(selection) != (gint)sizeof(*carried)) return FALSE;
    memcpy(carried, gtk_selection_data_get_data(selection), sizeof(*carried));
    return carried->window != None;
}

/* A window from another monitor's overview moves to the monitor this one covers. */
static void move_to_this_monitor(struct Overview *o, struct Carried *carried)
{
    if (!o->monitor || carried->monitor == o->monitor) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(o->monitor, &area);
    XEvent event = {0};
    event.xclient = (XClientMessageEvent){.type = ClientMessage, .display = o->x, .window = carried->window,
        .message_type = o->to_monitor, .format = 32,
        .data.l = {(area.x + area.width / 2) * o->scale, (area.y + area.height / 2) * o->scale, 0, 0, 0}};
    XSendEvent(o->x, o->root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(o->x);
}

static void mark_target(GtkWidget *widget, gboolean on)
{
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    if (on) gtk_style_context_add_class(style, "fg-drop-target");
    else gtk_style_context_remove_class(style, "fg-drop-target");
    g_object_set_data(G_OBJECT(widget), "fg-drop-target", GINT_TO_POINTER(on));
    GtkWidget *picture = g_object_get_data(G_OBJECT(widget), "fg-picture");
    if (picture) gtk_widget_queue_draw(picture);
}

static GdkMonitor *source_monitor(GdkDragContext *context)
{
    GtkWidget *source = gtk_drag_get_source_widget(context);
    struct Tile *tile = source ? g_object_get_data(G_OBJECT(source), "fg-preview-tile") : NULL;
    return tile ? tile->overview->monitor : NULL;
}

static gboolean drag_motion(GtkWidget *widget, GdkDragContext *context, gint x, gint y, guint time, gpointer data)
{
    (void)x; (void)y;
    struct Overview *o = data;
    /* The previews themselves take only windows from another monitor. */
    if (widget == o->lane && (!o->monitor || source_monitor(context) == o->monitor)) {
        gdk_drag_status(context, 0, time);
        return FALSE;
    }
    if (!g_object_get_data(G_OBJECT(widget), "fg-drop-target")) mark_target(widget, TRUE);
    gdk_drag_status(context, GDK_ACTION_MOVE, time);
    return TRUE;
}

static void drag_leave(GtkWidget *widget, GdkDragContext *context, guint time, gpointer data)
{
    (void)context; (void)time; (void)data;
    mark_target(widget, FALSE);
}

static void accept_drop(GtkWidget *widget, GdkDragContext *context, GtkSelectionData *selection, struct Carried *out)
{
    (void)widget;
    (void)context;
    if (!read_carried(selection, out)) out->window = None;
}

static void drop_on_lane(GtkWidget *widget, GdkDragContext *context, gint x, gint y, GtkSelectionData *selection,
                         guint info, guint time, gpointer data)
{
    (void)x; (void)y; (void)info; (void)time;
    struct Overview *o = data;
    struct Carried carried;
    accept_drop(widget, context, selection, &carried);
    mark_target(widget, FALSE);
    if (carried.window) move_to_this_monitor(o, &carried);
}

static void make_drop_target(GtkWidget *widget, GCallback received, gpointer data)
{
    gtk_drag_dest_set(widget, GTK_DEST_DEFAULT_DROP, &carried_target, 1, GDK_ACTION_MOVE);
    g_signal_connect(widget, "drag-motion", G_CALLBACK(drag_motion), data);
    g_signal_connect(widget, "drag-leave", G_CALLBACK(drag_leave), data);
    g_signal_connect(widget, "drag-data-received", received, data);
}

/* Pixel sizes chosen in Settings, times the accessibility text size; attributes win over the stylesheet. */
static void text_size(GtkWidget *label, int pixels)
{
    PangoAttrList *list = pango_attr_list_new();
    pango_attr_list_insert(list, pango_attr_size_new_absolute((int)(pixels * fg_access_text_scale() * PANGO_SCALE)));
    gtk_label_set_attributes(GTK_LABEL(label), list);
    pango_attr_list_unref(list);
}

static void read_caption_sizes(struct Overview *o)
{
    o->title_size = 13;
    o->icon_size = 18;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (!schema) return;
    if (g_settings_schema_has_key(schema, "overview-title-size") && g_settings_schema_has_key(schema, "overview-icon-size")) {
        GSettings *settings = g_settings_new_full(schema, NULL, NULL);
        o->title_size = g_settings_get_int(settings, "overview-title-size");
        o->icon_size = g_settings_get_int(settings, "overview-icon-size");
        g_object_unref(settings);
    }
    g_settings_schema_unref(schema);
}

static GtkWidget *make_tile(struct Overview *o, Window window)
{
    struct Tile *tile = g_new0(struct Tile, 1);
    tile->overview = o;
    tile->display = o->display;
    tile->x = o->x;
    tile->window = window;
    GtkWidget *button = gtk_button_new();
    tile->button = button;
    gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
    tile->icon = window_icon(o, window);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-preview");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    tile->picture = gtk_drawing_area_new();
    gtk_widget_set_size_request(tile->picture, 154 + 2 * SHADE, 104 + 2 * SHADE);
    /* Under the picture: the app icon and window title in a pill, as in the Wayland overview. */
    GtkWidget *caption = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, MAX(7, o->title_size / 2));
    tile->caption = caption;
    gtk_style_context_add_class(gtk_widget_get_style_context(caption), "fg-preview-title");
    gtk_widget_set_halign(caption, GTK_ALIGN_CENTER);
    if (tile->icon) {
        int size = o->icon_size * o->scale;
        GdkPixbuf *small = gdk_pixbuf_scale_simple(tile->icon, size, size, GDK_INTERP_BILINEAR);
        cairo_surface_t *sharp = gdk_cairo_surface_create_from_pixbuf(small, o->scale, NULL);
        GtkWidget *image = gtk_image_new_from_surface(sharp);
        cairo_surface_destroy(sharp);
        g_object_unref(small);
        gtk_box_pack_start(GTK_BOX(caption), image, FALSE, FALSE, 0);
    }
    tile->name = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(tile->name), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(tile->name), 28);
    gtk_label_set_single_line_mode(GTK_LABEL(tile->name), TRUE);
    gtk_label_set_xalign(GTK_LABEL(tile->name), 0);
    tile->status = gtk_label_new("Minimized");
    gtk_style_context_add_class(gtk_widget_get_style_context(tile->status), "fg-secondary");
    text_size(tile->name, o->title_size);
    text_size(tile->status, o->title_size - 1);
    gtk_widget_set_no_show_all(tile->status, TRUE);
    gtk_box_pack_start(GTK_BOX(caption), tile->name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(caption), tile->status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), tile->picture, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), caption, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), box);
    g_object_set_data_full(G_OBJECT(button), "fg-preview-tile", tile, free_tile);
    g_signal_connect(tile->picture, "draw", G_CALLBACK(draw_tile), tile);
    g_signal_connect(button, "clicked", G_CALLBACK(activate_window), tile);
    g_signal_connect_swapped(button, "state-flags-changed", G_CALLBACK(gtk_widget_queue_draw), tile->picture);
    g_signal_connect(button, "button-press-event", G_CALLBACK(tile_menu), tile);
    gtk_widget_add_events(button, GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(button, "motion-notify-event", G_CALLBACK(tile_motion), tile);
    g_signal_connect(button, "leave-notify-event", G_CALLBACK(tile_leave), tile);
    gtk_drag_source_set(button, GDK_BUTTON1_MASK, &carried_target, 1, GDK_ACTION_MOVE);
    g_signal_connect(button, "drag-begin", G_CALLBACK(drag_begin), tile);
    g_signal_connect(button, "drag-end", G_CALLBACK(drag_end), tile);
    g_signal_connect(button, "drag-data-get", G_CALLBACK(drag_data_get), tile);
    gtk_flow_box_insert(GTK_FLOW_BOX(o->row), button, -1);
    gtk_widget_set_can_focus(gtk_widget_get_parent(button), FALSE);
    gtk_widget_show_all(button);
    return button;
}

static void size_cards(struct Overview *o)
{
    int count = (int)g_hash_table_size(o->buttons);
    if (!count) return;
    /* The workspace strip sits above the previews; the grid takes the rest. Pick the column count that
     * gives the largest previews (assuming 16:10 windows), at most three rows before scrolling. */
    int strip = 0, caption = 28;
    gtk_widget_get_preferred_height(o->strip, NULL, &strip);
    int lane_height = o->lane_height - MAX(112, strip + 9);
    GHashTableIter iter;
    gpointer button;
    g_hash_table_iter_init(&iter, o->buttons);
    while (g_hash_table_iter_next(&iter, NULL, &button)) {
        struct Tile *tile = g_object_get_data(G_OBJECT(button), "fg-preview-tile");
        int natural = 0;
        gtk_widget_get_preferred_height(tile->caption, NULL, &natural);
        caption = MAX(caption, natural);
    }
    int cols = 1, rows = 1, box_width = 96, box_height = 80;
    double best = -1;
    for (int c = 1; c <= MIN(count, 4); ++c) {
        int r = MIN(3, (count + c - 1) / c);
        int bw = MAX(96, (o->lane_width - 12*(c-1)) / c - 18 - 2 * SHADE);
        int bh = MAX(80, (lane_height - 40 - 10*(r-1)) / r - 22 - caption - 2 * SHADE);
        double size = MIN(bw / 16.0, bh / 10.0);
        if (size > best + 0.5) { best = size; cols = c; rows = r; box_width = bw; box_height = bh; }
    }
    (void)rows;
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(o->row), cols);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(o->row), cols);
    int beside = o->icon_size + MAX(7, o->title_size / 2) + 21; /* the icon, its gap and the pill's padding */
    double letter = o->title_size * fg_access_text_scale() * 0.56;
    g_hash_table_iter_init(&iter, o->buttons);
    gdk_x11_display_error_trap_push(o->display);
    while (g_hash_table_iter_next(&iter, NULL, &button)) {
        struct Tile *tile = g_object_get_data(G_OBJECT(button), "fg-preview-tile");
        XWindowAttributes attr;
        if (!XGetWindowAttributes(o->x, tile->window, &attr) || attr.width < 1 || attr.height < 1) continue;
        double scale = MIN((double)box_width/attr.width, (double)box_height/attr.height);
        /* A caption wider than its preview would push the columns out of the lane. */
        int width = MAX(1,(int)(attr.width*scale)) + 2 * SHADE;
        gtk_label_set_max_width_chars(GTK_LABEL(tile->name), CLAMP((int)((width - beside) / letter), 3, 48));
        gtk_widget_set_size_request(tile->picture, width,
                                    MAX(1,(int)(attr.height*scale)) + 2 * SHADE);
    }
    gdk_x11_display_error_trap_pop_ignored(o->display);
}

void fg_x11_previews_set_viewport(GtkWidget *previews, int width, int height)
{
    struct Overview *o = g_object_get_data(G_OBJECT(previews), "fg-x11-preview-state");
    o->lane_width = width;
    o->lane_height = height;
    size_cards(o);
}

static unsigned cardinal(struct Overview *o, Window w, Atom property, unsigned fallback)
{
    unsigned long count;
    unsigned long *value = (unsigned long *)read_property(o, w, property, XA_CARDINAL, 1, 32, &count);
    unsigned result = count ? (unsigned)value[0] : fallback;
    if (value) XFree(value);
    return result;
}

/* The monitor area in X pixels, or the whole root window. */
static gboolean bounds(struct Overview *o, GdkRectangle *area)
{
    if (o->monitor) {
        gdk_monitor_get_geometry(o->monitor, area);
        *area = (GdkRectangle){area->x * o->scale, area->y * o->scale, area->width * o->scale, area->height * o->scale};
        return area->width > 0 && area->height > 0;
    }
    XWindowAttributes root;
    if (!XGetWindowAttributes(o->x, o->root, &root) || root.width < 1 || root.height < 1) return FALSE;
    *area = (GdkRectangle){0, 0, root.width, root.height};
    return TRUE;
}

/* A window belongs to the monitor nearest to its middle. */
static gboolean on_monitor(struct Overview *o, Window id)
{
    if (!o->monitor) return TRUE;
    XWindowAttributes a;
    Window child;
    int x, y;
    if (!XGetWindowAttributes(o->x, id, &a) || !XTranslateCoordinates(o->x, id, o->root, 0, 0, &x, &y, &child))
        return FALSE;
    int cx = (x + a.width / 2) / o->scale, cy = (y + a.height / 2) / o->scale;
    return gdk_display_get_monitor_at_point(o->display, cx, cy) == o->monitor;
}

static void send_root_message(struct Overview *o, Window window, Atom type, long a, long b)
{
    XEvent event = {0};
    event.xclient = (XClientMessageEvent){.type = ClientMessage, .display = o->x, .window = window,
        .message_type = type, .format = 32, .data.l = {a, b, 2, 0, 0}};
    XSendEvent(o->x, o->root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(o->x);
}

static gboolean draw_workspace(GtkWidget *widget, cairo_t *cr, gpointer data)
{
    struct Overview *o = data;
    unsigned index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(widget), "fg-workspace"));
    int w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    GdkRectangle root;
    gdk_x11_display_error_trap_push(o->display);
    if (!bounds(o, &root)) {
        gdk_x11_display_error_trap_pop_ignored(o->display);
        return FALSE;
    }
    /* The wallpaper in miniature with the workspace's windows on it; the accent ring marks the current one. */
    double inset = 5;
    double scale = MIN((w - 2 * inset) / root.width, (h - 2 * inset) / root.height);
    double tw = root.width * scale, th = root.height * scale;
    cairo_translate(cr, (w - tw) / 2, (h - th) / 2);
    GdkRGBA accent = {0.04, 0.52, 1.0, 1.0};
    gtk_style_context_lookup_color(gtk_widget_get_style_context(widget), "stillo_accent", &accent);
    gboolean target = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(gtk_widget_get_parent(gtk_widget_get_parent(widget))),
                                                        "fg-drop-target"));
    if (index == o->current || target) {
        cairo_save(cr);
        cairo_translate(cr, -4, -4);
        rounded(cr, (int)tw + 8, (int)th + 8, 10);
        cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 1);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
    cairo_save(cr);
    rounded(cr, (int)tw, (int)th, 7);
    cairo_clip(cr);
    fg_paint_wallpaper_thumb(widget, cr, tw, th);
    cairo_restore(cr);
    rounded(cr, (int)tw, (int)th, 7);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.22);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    unsigned long count;
    Window *list = (Window *)read_property(o, o->root, o->list, XA_WINDOW, 65536, 32, &count);
    for (unsigned long i = 0; i < count; ++i) {
        unsigned ws = cardinal(o, list[i], o->wm_desktop, 0);
        if (ws != index || property_has(o, list[i], o->type, o->dock, o->desktop) ||
            property_has(o, list[i], o->state, o->hidden, o->skip)) continue;
        XWindowAttributes a;
        Window child;
        int x, y;
        if (!XGetWindowAttributes(o->x, list[i], &a) ||
            !XTranslateCoordinates(o->x, list[i], o->root, 0, 0, &x, &y, &child)) continue;
        GdkRectangle box = {x, y, a.width, a.height};
        if (!gdk_rectangle_intersect(&box, &root, NULL)) continue;
        x -= root.x;
        y -= root.y;
        cairo_rectangle(cr, x * scale + 0.5, y * scale + 0.5, MAX(2, a.width * scale - 1), MAX(2, a.height * scale - 1));
        cairo_set_source_rgba(cr, 1, 1, 1, 0.34);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.75);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    if (list) XFree(list);
    gdk_x11_display_error_trap_pop_ignored(o->display);
    if (target) {
        /* A window dragged over this desktop tints it with the accent. */
        rounded(cr, (int)tw, (int)th, 7);
        cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.30);
        cairo_fill(cr);
    }
    return TRUE;
}

static void send_to_workspace(struct Overview *o, Window window, unsigned index)
{
    send_root_message(o, window, o->wm_desktop, index, gtk_get_current_event_time());
}

static void drop_on_workspace(GtkWidget *widget, GdkDragContext *context, gint x, gint y, GtkSelectionData *selection,
                              guint info, guint time, gpointer data)
{
    (void)x; (void)y; (void)info; (void)time;
    struct Overview *o = data;
    struct Carried carried;
    accept_drop(widget, context, selection, &carried);
    mark_target(widget, FALSE);
    if (!carried.window) return;
    move_to_this_monitor(o, &carried);
    send_to_workspace(o, carried.window, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(widget), "fg-workspace")));
}

/* ---- The "+" after the desktops: adds one; a window dropped on it moves there. ---- */

struct Pending {
    struct Overview *overview;
    Window window;
    unsigned index;
    guint tries;
};

/* The window manager adds the desktop when it sees the new setting; the window waits for it. */
static gboolean send_when_ready(gpointer data)
{
    struct Pending *p = data;
    struct Overview *o = p->overview;
    gdk_x11_display_error_trap_push(o->display);
    unsigned count = cardinal(o, o->root, o->desktops, 1);
    if (count > p->index) send_to_workspace(o, p->window, p->index);
    gdk_x11_display_error_trap_pop_ignored(o->display);
    return count <= p->index && ++p->tries < 40 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static gboolean add_desktop(struct Overview *o, Window window)
{
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (!schema) return FALSE;
    g_settings_schema_unref(schema);
    GSettings *settings = g_settings_new("org.stillo.desktop");
    unsigned count = MAX(1, cardinal(o, o->root, o->desktops, 1));
    gboolean ok = count < WORKSPACES_MAX && g_settings_set_int(settings, "workspace-count", (int)count + 1);
    g_settings_sync();
    g_object_unref(settings);
    if (ok && window) {
        struct Pending *p = g_new0(struct Pending, 1);
        *p = (struct Pending){o, window, count, 0};
        g_timeout_add_full(G_PRIORITY_DEFAULT, 50, send_when_ready, p, g_free);
    }
    return ok;
}

static void add_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    add_desktop(data, None);
}

static void drop_on_add(GtkWidget *widget, GdkDragContext *context, gint x, gint y, GtkSelectionData *selection,
                        guint info, guint time, gpointer data)
{
    (void)x; (void)y; (void)info; (void)time;
    struct Overview *o = data;
    struct Carried carried;
    accept_drop(widget, context, selection, &carried);
    mark_target(widget, FALSE);
    if (!carried.window) return;
    move_to_this_monitor(o, &carried);
    add_desktop(o, carried.window);
}

static gboolean draw_add(GtkWidget *widget, cairo_t *cr, gpointer data)
{
    (void)data;
    int w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    gboolean target = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(gtk_widget_get_parent(gtk_widget_get_parent(widget))),
                                                        "fg-drop-target"));
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA accent = {0.04, 0.52, 1.0, 1.0}, ink = {1, 1, 1, 1};
    gtk_style_context_lookup_color(style, "stillo_accent", &accent);
    gtk_style_context_lookup_color(style, "stillo_ink", &ink);
    double inset = 5, tw = w - 2 * inset, th = h - 2 * inset;
    cairo_translate(cr, inset, inset);
    rounded(cr, (int)tw, (int)th, 7);
    if (target) cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.55);
    else cairo_set_source_rgba(cr, 0.12, 0.12, 0.13, 0.55);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, target ? 0.9 : 0.22);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    double arm = MIN(tw, th) * 0.16;
    cairo_move_to(cr, tw / 2 - arm, th / 2);
    cairo_line_to(cr, tw / 2 + arm, th / 2);
    cairo_move_to(cr, tw / 2, th / 2 - arm);
    cairo_line_to(cr, tw / 2, th / 2 + arm);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_stroke(cr);
    return TRUE;
}

static void choose_workspace(GtkButton *button, gpointer data)
{
    struct Overview *o = data;
    unsigned index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "fg-workspace"));
    send_root_message(o, o->root, o->current_desktop, index, gtk_get_current_event_time());
}

static void rebuild_strip(struct Overview *o)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(o->strip));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(c->data);
    g_list_free(children);
    gtk_widget_set_visible(o->strip, TRUE);
    for (unsigned i = 0; i < o->count; ++i) {
        GtkWidget *button = gtk_button_new();
        GtkWidget *picture = gtk_drawing_area_new();
        gtk_widget_set_size_request(picture, 122, 76);
        g_object_set_data(G_OBJECT(picture), "fg-workspace", GUINT_TO_POINTER(i));
        g_object_set_data(G_OBJECT(button), "fg-workspace", GUINT_TO_POINTER(i));
        g_signal_connect(picture, "draw", G_CALLBACK(draw_workspace), o);
        g_signal_connect(button, "clicked", G_CALLBACK(choose_workspace), o);
        GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
        gtk_box_pack_start(GTK_BOX(column), picture, FALSE, FALSE, 0);
        char *caption = g_strdup_printf("Desktop %u", i + 1);
        GtkWidget *label = gtk_label_new(caption);
        g_free(caption);
        gtk_style_context_add_class(gtk_widget_get_style_context(label), "fg-workspace-label");
        gtk_box_pack_start(GTK_BOX(column), label, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), column);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-preview");
        char *name = g_strdup_printf(i == o->current ? "Workspace %u, current" : "Workspace %u", i + 1);
        gtk_widget_set_tooltip_text(button, name);
        atk_object_set_name(gtk_widget_get_accessible(button), name);
        g_free(name);
        g_object_set_data(G_OBJECT(button), "fg-picture", picture);
        make_drop_target(button, G_CALLBACK(drop_on_workspace), o);
        gtk_box_pack_start(GTK_BOX(o->strip), button, FALSE, FALSE, 0);
        gtk_widget_show_all(button);
    }
    if (o->count < WORKSPACES_MAX) {
        GtkWidget *button = gtk_button_new();
        GtkWidget *picture = gtk_drawing_area_new();
        gtk_widget_set_size_request(picture, 122, 76);
        g_signal_connect(picture, "draw", G_CALLBACK(draw_add), o);
        GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
        gtk_box_pack_start(GTK_BOX(column), picture, FALSE, FALSE, 0);
        GtkWidget *label = gtk_label_new("New Desktop");
        gtk_style_context_add_class(gtk_widget_get_style_context(label), "fg-workspace-label");
        gtk_box_pack_start(GTK_BOX(column), label, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), column);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-preview");
        gtk_widget_set_tooltip_text(button, "Add a desktop; drop a window here to move it there");
        atk_object_set_name(gtk_widget_get_accessible(button), "New desktop");
        g_object_set_data(G_OBJECT(button), "fg-picture", picture);
        g_signal_connect(button, "clicked", G_CALLBACK(add_clicked), o);
        make_drop_target(button, G_CALLBACK(drop_on_add), o);
        gtk_box_pack_start(GTK_BOX(o->strip), button, FALSE, FALSE, 0);
        gtk_widget_show_all(button);
    }
}

static void move_window(GtkMenuItem *item, gpointer data)
{
    struct Tile *tile = data;
    unsigned index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(item), "fg-workspace"));
    send_root_message(tile->overview, tile->window, tile->overview->wm_desktop, index, 2);
}

static void close_window(GtkMenuItem *item, gpointer data)
{
    (void)item;
    struct Tile *tile = data;
    send_root_message(tile->overview, tile->window, tile->overview->close, gtk_get_current_event_time(), 2);
}

static gboolean tile_menu(GtkWidget *button, GdkEventButton *event, gpointer data)
{
    struct Tile *tile = data;
    struct Overview *o = tile->overview;
    if (event->type == GDK_BUTTON_PRESS && event->button == GDK_BUTTON_PRIMARY &&
        (gtk_widget_get_state_flags(button) & (GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_FOCUSED)) &&
        on_close(tile, event->x, event->y)) {
        close_from_preview(tile);
        return TRUE;
    }
    if (event->type != GDK_BUTTON_PRESS || event->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkWidget *menu = gtk_menu_new();
    for (unsigned i = 0; o->count > 1 && i < o->count; ++i) {
        if (i == o->current) continue;
        char *label = g_strdup_printf("Move to Workspace %u", i + 1);
        GtkWidget *item = gtk_menu_item_new_with_label(label);
        g_free(label);
        g_object_set_data(G_OBJECT(item), "fg-workspace", GUINT_TO_POINTER(i));
        g_signal_connect(item, "activate", G_CALLBACK(move_window), tile);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    if (o->count > 1) gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    GtkWidget *close = gtk_menu_item_new_with_label("Close");
    g_signal_connect(close, "activate", G_CALLBACK(close_window), tile);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), close);
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), button, NULL);
    g_signal_connect(menu, "deactivate", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
    return TRUE;
}

static void update_windows(struct Overview *o)
{
    unsigned long count;
    GHashTable *seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    gdk_x11_display_error_trap_push(o->display);
    o->count = MAX(1, cardinal(o, o->root, o->desktops, 1));
    o->current = cardinal(o, o->root, o->current_desktop, 0);
    if (o->count != o->listed_count || o->current != o->listed_current) {
        o->listed_count = o->count;
        o->listed_current = o->current;
        rebuild_strip(o);
    }
    gtk_widget_queue_draw(o->strip);
    Window *list = (Window *)read_property(o, o->root, o->list, XA_WINDOW, 65536, 32, &count);
    o->listed_anywhere = 0;
    for (unsigned long i = 0; i < count; ++i) {
        Window id = list[i];
        if (property_has(o, id, o->type, o->dock, o->desktop) ||
            property_has(o, id, o->state, o->skip, o->skip)) continue;
        unsigned ws = cardinal(o, id, o->wm_desktop, o->current);
        if (ws != o->current && ws != 0xFFFFFFFFu) continue;
        ++o->listed_anywhere;
        if (!on_monitor(o, id)) continue;
        gpointer key = GSIZE_TO_POINTER((gsize)id);
        g_hash_table_add(seen, key);
        GtkWidget *button = g_hash_table_lookup(o->buttons, key);
        if (!button) {
            button = make_tile(o, id);
            g_hash_table_insert(o->buttons, key, button);
        }
        title(g_object_get_data(G_OBJECT(button), "fg-preview-tile"));
    }
    if (list) XFree(list);
    gdk_x11_display_error_trap_pop_ignored(o->display);
    GHashTableIter iter;
    gpointer key, button;
    g_hash_table_iter_init(&iter, o->buttons);
    while (g_hash_table_iter_next(&iter, &key, &button)) {
        if (!g_hash_table_contains(seen, key)) {
            g_hash_table_iter_remove(&iter);
            gtk_widget_destroy(gtk_widget_get_parent(button));
        }
    }
    g_hash_table_unref(seen);
    size_cards(o);
}

static gboolean refresh(gpointer data)
{
    struct Overview *o = data;
    if (++o->ticks % 5 == 0) update_windows(o);
    gtk_widget_queue_draw(o->row);
    return G_SOURCE_CONTINUE;
}

static void mapped(GtkWidget *widget, gpointer data)
{
    (void)widget;
    struct Overview *o = data;
    if (!o->timer) o->timer = g_timeout_add(200, refresh, o);
}

static void unmapped(GtkWidget *widget, gpointer data)
{
    (void)widget;
    struct Overview *o = data;
    g_clear_handle_id(&o->timer, g_source_remove);
}

static void free_overview(gpointer data)
{
    struct Overview *o = data;
    g_clear_handle_id(&o->timer, g_source_remove);
    g_hash_table_unref(o->buttons);
    g_free(o);
}

GtkWidget *fg_x11_previews_new(GdkMonitor *monitor)
{
    GdkDisplay *display = gdk_display_get_default();
    if (!GDK_IS_X11_DISPLAY(display)) return NULL;
    Display *x = gdk_x11_display_get_xdisplay(display);
    int screen = gdk_x11_screen_get_screen_number(gdk_display_get_default_screen(display));
    int event_base, error_base, major = 0, minor = 0;
    gboolean composite = XCompositeQueryExtension(x, &event_base, &error_base) &&
        XCompositeQueryVersion(x, &major, &minor) && (major > 0 || minor >= 2);
    struct Overview *o = g_new0(struct Overview, 1);
    o->display = display; o->x = x; o->root = RootWindow(x, screen);
    o->monitor = monitor;
    o->scale = MAX(1, gdk_window_get_scale_factor(gdk_get_default_root_window()));
    read_caption_sizes(o);
    o->list = XInternAtom(x, "_NET_CLIENT_LIST", False);
    o->type = XInternAtom(x, "_NET_WM_WINDOW_TYPE", False);
    o->dock = XInternAtom(x, "_NET_WM_WINDOW_TYPE_DOCK", False);
    o->desktop = XInternAtom(x, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    o->state = XInternAtom(x, "_NET_WM_STATE", False);
    o->skip = XInternAtom(x, "_NET_WM_STATE_SKIP_TASKBAR", False);
    o->name = XInternAtom(x, "_NET_WM_NAME", False);
    o->utf8 = XInternAtom(x, "UTF8_STRING", False);
    o->can_capture = composite;
    o->hidden = XInternAtom(x, "_NET_WM_STATE_HIDDEN", False);
    o->saved = XInternAtom(x, "_STILLO_MINIMIZED_PREVIEW", False);
    o->icon = XInternAtom(x, "_NET_WM_ICON", False);
    o->activate = XInternAtom(x, "_NET_ACTIVE_WINDOW", False);
    o->wm_desktop = XInternAtom(x, "_NET_WM_DESKTOP", False);
    o->current_desktop = XInternAtom(x, "_NET_CURRENT_DESKTOP", False);
    o->desktops = XInternAtom(x, "_NET_NUMBER_OF_DESKTOPS", False);
    o->close = XInternAtom(x, "_NET_CLOSE_WINDOW", False);
    o->to_monitor = XInternAtom(x, "_STILLO_MOVE_TO_MONITOR", False);
    o->listed_count = G_MAXUINT;
    o->strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_halign(o->strip, GTK_ALIGN_CENTER);
    gtk_widget_set_no_show_all(o->strip, TRUE);
    o->lane_width = 400;
    o->lane_height = 360;
    o->buttons = g_hash_table_new(g_direct_hash, g_direct_equal);
    o->row = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(o->row), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(o->row), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(o->row), 2);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(o->row), 9);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(o->row), 8);
    gtk_widget_set_valign(o->row, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(o->row), "fg-window-grid");
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 135);
    GtkWidget *group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
    gtk_widget_set_halign(group, GTK_ALIGN_CENTER);
    /* The strip stays at the top, also when this monitor has no windows; the previews centre below it. */
    gtk_widget_set_valign(group, GTK_ALIGN_FILL);
    GtkWidget *heading = gtk_label_new("Windows");
    gtk_label_set_xalign(GTK_LABEL(heading), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(heading), "fg-window-section");
    gtk_box_pack_start(GTK_BOX(group), o->strip, FALSE, FALSE, 0);
    /* Mission Control style: the strip and the previews speak for themselves; the heading stays for
     * assistive technology only. */
    gtk_widget_set_no_show_all(heading, TRUE);
    gtk_box_pack_start(GTK_BOX(group), heading, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(group), o->row, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(scroll), group);
    g_object_set_data_full(G_OBJECT(scroll), "fg-x11-preview-state", o, free_overview);
    o->lane = scroll;
    make_drop_target(scroll, G_CALLBACK(drop_on_lane), o);
    g_signal_connect(scroll, "map", G_CALLBACK(mapped), o);
    g_signal_connect(scroll, "unmap", G_CALLBACK(unmapped), o);
    update_windows(o);
    unsigned long all = 0;
    Window *every = (Window *)read_property(o, o->root, o->list, XA_WINDOW, 65536, 32, &all);
    if (every) XFree(every);
    /* Another workspace may hold windows even when this one is empty. */
    if (o->listed_anywhere == 0 && (o->count < 2 || all == 0)) {
        g_object_ref_sink(scroll);
        gtk_widget_destroy(scroll);
        g_object_unref(scroll);
        return NULL;
    }
    return scroll;
}


GtkWidget *fg_x11_previews_first(GtkWidget *previews)
{
    struct Overview *o = g_object_get_data(G_OBJECT(previews), "fg-x11-preview-state");
    GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(o->row), 0);
    return child ? gtk_bin_get_child(GTK_BIN(child)) : NULL;
}
