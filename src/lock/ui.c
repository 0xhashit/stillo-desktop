/* The lock screen picture and its input: a large clock and date over the blurred wallpaper, battery and
 * network at the top right, then, on the active display, the player that is playing, notifications that
 * arrived while locked, and the user's picture, name and password field. The active display is the
 * preferred one at first and then whichever the pointer moves to; the others show the clock.
 * Drawing is plain cairo and Pango so the same code serves the Wayland and Xorg backends. */
#include "lock.h"
#include "background.h"
#include "dynamic.h"
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <locale.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-compose.h>

#define MAX_PASSWORD 1024
#define GROUPS_SHOWN 3
#define COLUMN 360.0

void (*fg_ui_redraw)(void);
void (*fg_ui_unlock)(void);

/* Stillo's dark accent, and the neutral greys of its frosted surfaces. */
static const double accent[3] = {0x0a / 255.0, 0x84 / 255.0, 0xff / 255.0};
#define GLASS 1, 1, 1, 0.14
#define GLASS_EDGE 1, 1, 1, 0.12

static GSettings *desktop, *interface, *background;
static bool show_media = true, show_notes = true, show_content = false, animations = true, twelve_hour;
static double text_scale = 1;
static char *user_name, *real_name, *layout_name;
static cairo_surface_t *avatar;
static const char *display_font = "Inter Display";

static char *password; /* locked in memory, never swapped */
static size_t password_length;
static bool checking, caps_lock;
static int failures;
static char *pam_message;
static gint64 failed_at, shake_started, checking_started;
static guint animation_timer, clock_timer;

static struct xkb_context *compose_context;
static struct xkb_compose_state *compose;

static void redraw(void) {
    if (fg_ui_redraw) fg_ui_redraw();
}

/* ---- pictures ---- */

cairo_surface_t *fg_ui_surface_from_pixbuf(const GdkPixbuf *pixbuf) {
    int w = gdk_pixbuf_get_width(pixbuf), h = gdk_pixbuf_get_height(pixbuf);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surface);
    gdk_cairo_set_source_pixbuf(cr, pixbuf, 0, 0); /* paints into the image; needs no GDK display */
    cairo_paint(cr);
    cairo_destroy(cr);
    return surface;
}

/* Paint a picture filling a square (centre-cropped), clipped by the current path. */
static void paint_square(cairo_t *cr, cairo_surface_t *image, double x, double y, double side) {
    double w = cairo_image_surface_get_width(image), h = cairo_image_surface_get_height(image);
    double fill = side / MIN(w, h);
    cairo_save(cr);
    cairo_clip(cr);
    cairo_translate(cr, x + (side - w * fill) / 2, y + (side - h * fill) / 2);
    cairo_scale(cr, fill, fill);
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* ---- settings and the user ---- */

static GSettings *settings_if(const char *id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

static bool flag(GSettings *settings, const char *key, bool fallback) {
    if (!settings) return fallback;
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(settings, "settings-schema", &schema, NULL);
    return schema && g_settings_schema_has_key(schema, key) ? g_settings_get_boolean(settings, key) : fallback;
}

static void read_settings(void) {
    show_media = flag(desktop, "lock-show-media", true);
    show_notes = flag(desktop, "lock-show-notifications", true);
    show_content = flag(desktop, "lock-notification-content", false);
    animations = flag(interface, "enable-animations", true);
    twelve_hour = false;
    text_scale = 1;
    if (interface) {
        g_autofree char *format = g_settings_get_string(interface, "clock-format");
        twelve_hour = g_strcmp0(format, "12h") == 0;
        text_scale = CLAMP(g_settings_get_double(interface, "text-scaling-factor"), 1.0, 1.5);
    }
}

static void settings_changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    read_settings();
    redraw();
}

/* The picture AccountsService names (Settings > Users saves there), when it can be asked. */
static char *account_icon(void) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) return NULL;
    g_autoptr(GVariant) found = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts", "FindUserById",
        g_variant_new("(x)", (gint64)getuid()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, NULL);
    if (!found) return NULL;
    const char *path;
    g_variant_get(found, "(&o)", &path);
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", path, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.freedesktop.Accounts.User", "IconFile"), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, NULL, NULL);
    if (!reply) return NULL;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    return g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) && *g_variant_get_string(value, NULL)
               ? g_variant_dup_string(value, NULL) : NULL;
}

static cairo_surface_t *load_avatar(const char *user, const char *home) {
    g_autofree char *face = g_build_filename(home, ".face", NULL);
    g_autofree char *face_icon = g_build_filename(home, ".face.icon", NULL);
    g_autofree char *accounts = g_build_filename("/var/lib/AccountsService/icons", user, NULL);
    g_autofree char *named = account_icon();
    const char *paths[] = {named ? named : accounts, accounts, face, face_icon};
    for (size_t i = 0; i < G_N_ELEMENTS(paths); i++) {
        if (!g_file_test(paths[i], G_FILE_TEST_IS_REGULAR)) continue;
        g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file_at_scale(paths[i], 256, 256, TRUE, NULL);
        if (pixbuf) return fg_ui_surface_from_pixbuf(pixbuf);
    }
    return NULL;
}

static gboolean tick_clock(gpointer data);

/* Repaint just after each minute starts, to the millisecond. */
static void schedule_clock(void) {
    gint64 now = g_get_real_time() / 1000;
    guint wait = (guint)(60000 - now % 60000) + 20;
    clock_timer = g_timeout_add(wait, tick_clock, NULL);
}

static gboolean tick_clock(gpointer data) {
    (void)data;
    redraw();
    schedule_clock();
    return G_SOURCE_REMOVE;
}

/* The display face of Inter when the system has it, for the large clock. */
static void choose_fonts(void) {
    PangoFontMap *map = pango_cairo_font_map_get_default();
    PangoFontFamily **families = NULL;
    int count = 0;
    pango_font_map_list_families(map, &families, &count);
    bool found = false;
    for (int i = 0; i < count && !found; i++)
        found = g_ascii_strcasecmp(pango_font_family_get_name(families[i]), "Inter Display") == 0;
    g_free(families);
    if (!found) display_font = "Inter";
}

static void setup_compose(void) {
    const char *locale = setlocale(LC_CTYPE, NULL);
    if (!locale || g_str_equal(locale, "C")) locale = g_getenv("LC_ALL");
    if (!locale || !*locale) locale = g_getenv("LC_CTYPE");
    if (!locale || !*locale) locale = g_getenv("LANG");
    if (!locale || !*locale) locale = "C";
    compose_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_compose_table *table = compose_context ?
        xkb_compose_table_new_from_locale(compose_context, locale, XKB_COMPOSE_COMPILE_NO_FLAGS) : NULL;
    if (table) {
        compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
        xkb_compose_table_unref(table);
    }
}

void fg_ui_init(void) {
    setlocale(LC_ALL, "");
    password = mmap(NULL, MAX_PASSWORD + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (password == MAP_FAILED) password = g_malloc0(MAX_PASSWORD + 1);
    else mlock(password, MAX_PASSWORD + 1);
    madvise(password, MAX_PASSWORD + 1, MADV_DONTDUMP);
    desktop = settings_if("org.stillo.desktop");
    interface = settings_if("org.gnome.desktop.interface");
    background = fg_background_settings();
    read_settings();
    if (desktop) g_signal_connect(desktop, "changed", G_CALLBACK(settings_changed), NULL);
    if (interface) g_signal_connect(interface, "changed", G_CALLBACK(settings_changed), NULL);
    struct passwd *pw = getpwuid(getuid());
    user_name = g_strdup(pw ? pw->pw_name : g_get_user_name());
    real_name = g_strdup(g_get_real_name());
    if (!real_name || !*real_name || g_str_equal(real_name, "Unknown")) {
        g_free(real_name);
        real_name = g_strdup(user_name);
    }
    avatar = load_avatar(user_name, pw ? pw->pw_dir : g_get_home_dir());
    choose_fonts();
    setup_compose();
    fg_info_init(redraw);
    schedule_clock();
}

/* Set once the pointer has been moved to another display: from then on the field stays where it was taken. */
static bool pointer_chose;

/* The display set as preferred in Settings > Displays; without one the largest display (the first of
 * equal ones; the Xorg backend lists RandR's primary first). Displays still arriving re-run this, so it keeps no
 * earlier answer unless the pointer chose. */
void fg_ui_choose_primary(FgView **views, int count) {
    if (pointer_chose) {
        for (int i = 0; i < count; i++)
            if (views[i]->primary) return;
    }
    g_autofree char *preferred = NULL;
    if (desktop) {
        g_autoptr(GSettingsSchema) schema = NULL;
        g_object_get(desktop, "settings-schema", &schema, NULL);
        if (schema && g_settings_schema_has_key(schema, "preferred-display"))
            preferred = g_settings_get_string(desktop, "preferred-display");
    }
    int chosen = -1;
    for (int i = 0; i < count; i++)
        if (preferred && *preferred && g_strcmp0(views[i]->name, preferred) == 0) chosen = i;
    for (int i = 0; i < count && chosen < 0; i++) {
        int best = 0;
        for (int k = 1; k < count; k++)
            if ((long)views[k]->width * views[k]->height > (long)views[best]->width * views[best]->height) best = k;
        chosen = best;
    }
    if (chosen < 0) chosen = 0;
    for (int i = 0; i < count; i++) views[i]->primary = i == chosen;
}

bool fg_ui_activate(FgView *view, FgView **views, int count) {
    if (!view || view->primary) return false;
    pointer_chose = true;
    for (int i = 0; i < count; i++) views[i]->primary = views[i] == view;
    return true;
}

/* ---- the blurred wallpaper ---- */

/* Three passes of a box blur approach a Gaussian. Works on premultiplied ARGB in place. */
static void box_blur(cairo_surface_t *surface, int radius) {
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface) / 4;
    uint32_t *px = (uint32_t *)cairo_image_surface_get_data(surface);
    uint32_t *line = g_new(uint32_t, MAX(w, h));
    for (int pass = 0; pass < 6; pass++) {
        bool horizontal = pass % 2 == 0;
        int lines = horizontal ? h : w, length = horizontal ? w : h;
        for (int l = 0; l < lines; l++) {
            for (int i = 0; i < length; i++)
                line[i] = horizontal ? px[l * stride + i] : px[i * stride + l];
            uint32_t sum[4] = {0, 0, 0, 0};
            for (int i = -radius; i <= radius; i++) {
                uint32_t p = line[CLAMP(i, 0, length - 1)];
                for (int c = 0; c < 4; c++) sum[c] += (p >> (c * 8)) & 0xff;
            }
            int span = radius * 2 + 1;
            for (int i = 0; i < length; i++) {
                uint32_t out = 0;
                for (int c = 0; c < 4; c++) out |= (sum[c] / span) << (c * 8);
                if (horizontal) px[l * stride + i] = out;
                else px[i * stride + l] = out;
                uint32_t add = line[MIN(i + radius + 1, length - 1)], drop = line[MAX(i - radius, 0)];
                for (int c = 0; c < 4; c++) sum[c] += ((add >> (c * 8)) & 0xff) - ((drop >> (c * 8)) & 0xff);
            }
        }
    }
    g_free(line);
    cairo_surface_mark_dirty(surface);
}

static GdkPixbuf *load_picture(const char *file, int *real_w, int *real_h) {
    *real_w = *real_h = 0;
    if (!file || !gdk_pixbuf_get_file_info(file, real_w, real_h)) return NULL;
    /* The picture ends up blurred: a small copy is plenty and loads fast. */
    return gdk_pixbuf_new_from_file_at_scale(file, MIN(*real_w, 640), MIN(*real_h, 640), TRUE, NULL);
}

/* The wallpaper as the desktop shows it: a still picture, or the current frame of a dynamic set (two frames
 * blended during a transition). A .heic set that was never decoded shows Stillo's own picture. */
static void paint_wallpaper(cairo_t *cr, FgView *view) {
    bool dark = fg_background_dark(interface);
    g_autofree char *choice = fg_background_choice(background, view->name, dark);
    g_autofree char *file = fg_background_file(choice, dark);
    GdkRGBA color;
    fg_background_color(background, &color);
    FgFit fit = fg_background_fit(background);
    g_autofree char *from = NULL, *to = NULL;
    double blend = 0;
    g_autoptr(FgDynamic) set = NULL;
    if (file && fg_dynamic_candidate(file)) set = fg_dynamic_load(file, FALSE, NULL);
    if (set) {
        FgDynamicPrefs prefs;
        fg_dynamic_prefs_read(background, &prefs);
        FgDynamicFrame frame;
        fg_dynamic_frame_now(set, &prefs, dark, -1, &frame);
        fg_dynamic_prefs_clear(&prefs);
        from = g_strdup(frame.from);
        if (frame.to && frame.blend > 0) {
            to = g_strdup(frame.to);
            blend = frame.blend;
        }
    } else if (file && fg_dynamic_candidate(file)) {
        from = g_strdup(fg_background_builtin(dark));
    } else {
        from = g_steal_pointer(&file);
    }
    int w = 0, h = 0;
    g_autoptr(GdkPixbuf) picture = load_picture(from, &w, &h);
    if (!picture && from) picture = load_picture(fg_background_builtin(dark), &w, &h);
    fg_background_paint(cr, picture, w, h, fit, &color, view->width, view->height, view->scale);
    g_autoptr(GdkPixbuf) next = to ? load_picture(to, &w, &h) : NULL;
    if (next) {
        cairo_push_group(cr);
        fg_background_paint(cr, next, w, h, fit, &color, view->width, view->height, view->scale);
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, blend);
    }
}

static void build_backdrop(FgView *view, int bw, int bh) {
    if (view->backdrop) cairo_surface_destroy(view->backdrop);
    /* Paint small, blur, then scale up: the blur hides the low resolution and costs little. */
    int sw = MAX(bw / 12, 8), sh = MAX(bh / 12, 8);
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
    cairo_t *cr = cairo_create(small);
    cairo_scale(cr, (double)sw / view->width, (double)sh / view->height);
    paint_wallpaper(cr, view);
    cairo_destroy(cr);
    box_blur(small, MAX(2, sw / 70));
    view->backdrop = cairo_image_surface_create(CAIRO_FORMAT_RGB24, bw, bh);
    cr = cairo_create(view->backdrop);
    cairo_scale(cr, (double)bw / sw, (double)bh / sh);
    cairo_set_source_surface(cr, small, 0, 0);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_identity_matrix(cr);
    /* A neutral dim keeps white text readable on any picture, a little deeper at the top and bottom. */
    cairo_pattern_t *veil = cairo_pattern_create_linear(0, 0, 0, bh);
    cairo_pattern_add_color_stop_rgba(veil, 0, 0, 0, 0, 0.34);
    cairo_pattern_add_color_stop_rgba(veil, 0.4, 0, 0, 0, 0.16);
    cairo_pattern_add_color_stop_rgba(veil, 0.7, 0, 0, 0, 0.16);
    cairo_pattern_add_color_stop_rgba(veil, 1, 0, 0, 0, 0.42);
    cairo_set_source(cr, veil);
    cairo_paint(cr);
    cairo_pattern_destroy(veil);
    cairo_destroy(cr);
    cairo_surface_destroy(small);
    view->backdrop_w = bw;
    view->backdrop_h = bh;
}

void fg_ui_view_clear(FgView *view) {
    if (view->backdrop) cairo_surface_destroy(view->backdrop);
    view->backdrop = NULL;
    g_free(view->name);
    view->name = NULL;
}

/* ---- drawing helpers ---- */

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

static PangoLayout *text_in(cairo_t *cr, const char *family, const char *string, int weight, double px, double width,
                            int lines) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string(family);
    pango_font_description_set_weight(font, (PangoWeight)weight);
    pango_font_description_set_absolute_size(font, px * text_scale * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, string ? string : "", -1);
    if (width > 0) {
        pango_layout_set_width(layout, (int)(width * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_height(layout, lines > 1 ? -lines : -1);
        if (lines > 1) pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    }
    return layout;
}

static PangoLayout *text(cairo_t *cr, const char *string, int weight, double px, double width, int lines) {
    return text_in(cr, "Inter", string, weight, px, width, lines);
}

static double layout_width(PangoLayout *layout) {
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    return w;
}

static double layout_height(PangoLayout *layout) {
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    return h;
}

/* Draw a layout at x, y (top left), with a soft shadow when asked, and free it; returns its height. */
static double show_shadowed(cairo_t *cr, PangoLayout *layout, double x, double y, double alpha, double shadow) {
    if (shadow > 0) {
        for (int i = 0; i < 3; i++) {
            cairo_set_source_rgba(cr, 0, 0, 0, shadow / (i + 1));
            cairo_move_to(cr, x, y + 1 + i);
            pango_cairo_show_layout(cr, layout);
        }
    }
    cairo_set_source_rgba(cr, 1, 1, 1, alpha);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    double h = layout_height(layout);
    g_object_unref(layout);
    return h;
}

static double show(cairo_t *cr, PangoLayout *layout, double x, double y, double alpha) {
    return show_shadowed(cr, layout, x, y, alpha, 0);
}


/* A frosted card: neutral glass with a hairline edge and a faint shadow below. */
static void card(cairo_t *cr, double x, double y, double w, double h, double r) {
    rounded(cr, x, y + 2, w, h, r);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.10);
    cairo_fill(cr);
    rounded(cr, x, y, w, h, r);
    cairo_set_source_rgba(cr, GLASS);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, GLASS_EDGE);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

static void add_hit(FgView *view, double x, double y, double w, double h, int action) {
    if (view->hit_count >= (int)G_N_ELEMENTS(view->hits)) return;
    view->hits[view->hit_count++] = (FgHit){x, y, w, h, action};
}

/* ---- status icons ---- */

static void draw_battery(cairo_t *cr, double x, double y, int percent, bool is_charging) {
    cairo_set_source_rgba(cr, 1, 1, 1, 0.55);
    cairo_set_line_width(cr, 1.2);
    rounded(cr, x + 0.6, y + 0.6, 23, 11.5, 3.4);
    cairo_stroke(cr);
    rounded(cr, x + 24.6, y + 4, 2, 4.5, 1);
    cairo_fill(cr);
    double fill = 19 * CLAMP(percent, 0, 100) / 100.0;
    rounded(cr, x + 2.6, y + 2.6, MAX(fill, 2.5), 7.5, 1.8);
    if (percent <= 15 && !is_charging) cairo_set_source_rgba(cr, 1, 0.27, 0.23, 1);
    else if (is_charging) cairo_set_source_rgba(cr, 0.2, 0.84, 0.36, 1);
    else cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
    cairo_fill(cr);
    if (is_charging) {
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
        cairo_move_to(cr, x + 13.5, y + 1.2);
        cairo_line_to(cr, x + 8.5, y + 7);
        cairo_line_to(cr, x + 12, y + 7);
        cairo_line_to(cr, x + 10.5, y + 11);
        cairo_line_to(cr, x + 15.5, y + 5);
        cairo_line_to(cr, x + 12, y + 5);
        cairo_close_path(cr);
        cairo_fill(cr);
    }
}

/* The Wi-Fi fan: three filled sectors, the unlit ones faint. */
static void draw_wifi(cairo_t *cr, double cx, double y, int strength) {
    int bars = strength >= 67 ? 3 : strength >= 34 ? 2 : 1;
    double base = y + 13;
    for (int i = 2; i >= 0; i--) {
        double outer = 5 + i * 4.6, inner = outer - 3;
        cairo_set_source_rgba(cr, 1, 1, 1, i < bars ? 0.95 : 0.3);
        cairo_new_path(cr);
        cairo_arc(cr, cx, base, outer, -M_PI * 3 / 4, -M_PI / 4);
        if (i == 0) {
            cairo_line_to(cr, cx, base);
        } else {
            cairo_arc_negative(cr, cx, base, inner, -M_PI / 4, -M_PI * 3 / 4);
        }
        cairo_close_path(cr);
        cairo_fill(cr);
    }
}

/* Two linked screens, as the top bar's wired icon; crossed out when offline. */
static void draw_wired(cairo_t *cr, double x, double y, bool connected) {
    cairo_set_source_rgba(cr, 1, 1, 1, connected ? 0.95 : 0.45);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    rounded(cr, x + 0.75, y + 0.75, 9, 7, 1.5);
    rounded(cr, x + 8.25, y + 6.25, 9, 7, 1.5);
    cairo_stroke(cr);
    cairo_move_to(cr, x + 5.25, y + 7.75);
    cairo_line_to(cr, x + 5.25, y + 10.5);
    cairo_line_to(cr, x + 8.25, y + 10.5);
    cairo_stroke(cr);
    if (!connected) {
        cairo_move_to(cr, x - 1, y + 14);
        cairo_line_to(cr, x + 19, y - 1);
        cairo_stroke(cr);
    }
}

static void draw_status(cairo_t *cr, double width) {
    double x = width - 22, y = 16;
    bool is_charging = false;
    int percent = fg_info_battery(&is_charging);
    if (percent >= 0) {
        x -= 27;
        draw_battery(cr, x, y + 2, percent, is_charging);
        g_autofree char *label = g_strdup_printf("%d%%", percent);
        PangoLayout *layout = text(cr, label, 500, 13, -1, 1);
        x -= layout_width(layout) + 6;
        show(cr, layout, x, y, 0.92);
        x -= 16;
    }
    int strength = 0;
    int kind = fg_info_network(&strength);
    if (kind == FG_NET_WIFI) draw_wifi(cr, x - 10, y + 1, strength);
    else if (kind == FG_NET_WIRED || kind == FG_NET_OTHER) draw_wired(cr, x - 18, y + 2, true);
    else if (kind == FG_NET_NONE) draw_wired(cr, x - 18, y + 2, false);
    /* else NetworkManager is not running: show nothing */
}

/* ---- media ---- */

static void media_glyph(cairo_t *cr, int action, bool playing, double cx, double cy, double alpha) {
    cairo_set_source_rgba(cr, 1, 1, 1, alpha);
    if (action == FG_HIT_PLAY && playing) {
        rounded(cr, cx - 6, cy - 8, 4.2, 16, 1.4);
        rounded(cr, cx + 1.8, cy - 8, 4.2, 16, 1.4);
        cairo_fill(cr);
        return;
    }
    if (action == FG_HIT_PLAY) {
        cairo_move_to(cr, cx - 5, cy - 9);
        cairo_line_to(cr, cx + 9, cy);
        cairo_line_to(cr, cx - 5, cy + 9);
        cairo_close_path(cr);
        cairo_fill(cr);
        return;
    }
    double d = action == FG_HIT_NEXT ? 1 : -1;
    for (int i = 0; i < 2; i++) {
        double tip = cx + d * (i == 0 ? 0 : 8.5), back = tip - d * 8.5;
        cairo_move_to(cr, back, cy - 6);
        cairo_line_to(cr, tip, cy);
        cairo_line_to(cr, back, cy + 6);
        cairo_close_path(cr);
    }
    cairo_fill(cr);
}

static void music_tile(cairo_t *cr, double x, double y, double side) {
    cairo_pattern_t *tile = cairo_pattern_create_linear(x, y, x, y + side);
    cairo_pattern_add_color_stop_rgb(tile, 0, 0.55, 0.57, 0.60);
    cairo_pattern_add_color_stop_rgb(tile, 1, 0.36, 0.38, 0.41);
    cairo_set_source(cr, tile);
    cairo_paint(cr);
    cairo_pattern_destroy(tile);
    double s = side / 56;
    cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
    cairo_arc(cr, x + 21 * s, y + 37 * s, 4.8 * s, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_arc(cr, x + 36 * s, y + 34 * s, 4.8 * s, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_rectangle(cr, x + 24 * s, y + 18 * s, 2.2 * s, 19 * s);
    cairo_rectangle(cr, x + 39 * s, y + 15 * s, 2.2 * s, 19 * s);
    cairo_fill(cr);
    cairo_move_to(cr, x + 24 * s, y + 18 * s);
    cairo_line_to(cr, x + 41.2 * s, y + 13.5 * s);
    cairo_line_to(cr, x + 41.2 * s, y + 18 * s);
    cairo_line_to(cr, x + 24 * s, y + 22.5 * s);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static double draw_media(cairo_t *cr, FgView *view, const FgMedia *m, double x, double y) {
    const double h = 80, art = 56;
    card(cr, x, y, COLUMN, h, 20);
    double ax = x + 12, ay = y + (h - art) / 2;
    cairo_save(cr);
    rounded(cr, ax, ay, art, art, 9);
    if (m->art) {
        paint_square(cr, m->art, ax, ay, art);
    } else {
        cairo_clip(cr);
        music_tile(cr, ax, ay, art);
    }
    cairo_restore(cr);
    cairo_new_path(cr);
    double controls = 3 * 34;
    double tx = ax + art + 12, tw = COLUMN - (tx - x) - controls - 12;
    PangoLayout *title = text(cr, m->title, 600, 14, tw, 1);
    PangoLayout *artist = m->artist && *m->artist ? text(cr, m->artist, 400, 13, tw, 1) : NULL;
    PangoLayout *player = m->player && *m->player ? text(cr, m->player, 500, 11, tw, 1) : NULL;
    double block = layout_height(title) + (artist ? layout_height(artist) : 0) + (player ? layout_height(player) + 1 : 0);
    double ty = y + (h - block) / 2;
    if (player) ty += show(cr, player, tx, ty, 0.55) + 1;
    ty += show(cr, title, tx, ty, 0.96);
    if (artist) show(cr, artist, tx, ty, 0.68);
    double bx = x + COLUMN - controls - 10, cy = y + h / 2;
    int actions[] = {FG_HIT_PREVIOUS, FG_HIT_PLAY, FG_HIT_NEXT};
    bool enabled[] = {m->can_previous, true, m->can_next};
    for (int i = 0; i < 3; i++) {
        double cx = bx + 17 + i * 34;
        media_glyph(cr, actions[i], m->playing, cx, cy, enabled[i] ? 0.95 : 0.3);
        if (enabled[i]) add_hit(view, cx - 17, cy - 22, 34, 44, actions[i]);
    }
    return h;
}

/* ---- notifications, grouped by app ---- */

typedef struct {
    const char *app;
    const FgNote *newest;
    int count;
} Group;

static char *age(gint64 when) {
    gint64 seconds = (g_get_real_time() - when) / G_USEC_PER_SEC;
    if (seconds < 60) return g_strdup("now");
    if (seconds < 3600) return g_strdup_printf("%dm ago", (int)(seconds / 60));
    return g_strdup_printf("%dh ago", (int)(seconds / 3600));
}

/* The app's icon, found as the notification center finds it: the desktop entry the notification names,
 * else the installed app of that name, else the icon the notification sent. Looked up in the user's icon
 * theme without a display (the locker has none), once per app, at twice the size for sharp HiDPI. */
#define ICON_PX 48
static GHashTable *app_icons; /* "app\nentry\nicon" -> cairo_surface_t, or NULL when none was found */

static GDesktopAppInfo *app_info_for(const char *app, const char *entry) {
    if (entry && *entry) {
        g_autofree char *id = g_str_has_suffix(entry, ".desktop") ? g_strdup(entry) : g_strconcat(entry, ".desktop", NULL);
        GDesktopAppInfo *info = g_desktop_app_info_new(id);
        if (info) return info;
    }
    if (!app || !*app || g_str_equal(app, "Notification")) return NULL;
    /* An app whose name matches exactly wins; else the search's best hit. */
    g_autofree char *chosen = NULL;
    char ***found = g_desktop_app_info_search(app);
    for (int i = 0; found[i]; i++)
        for (int j = 0; found[i][j]; j++) {
            g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(found[i][j]);
            if (!info) continue;
            gboolean exact = g_ascii_strcasecmp(g_app_info_get_name(G_APP_INFO(info)), app) == 0;
            if (exact || !chosen) {
                g_free(chosen);
                chosen = g_strdup(found[i][j]);
            }
            if (exact) goto done;
        }
done:
    for (int i = 0; found[i]; i++) g_strfreev(found[i]);
    g_free(found);
    return chosen ? g_desktop_app_info_new(chosen) : NULL;
}

static cairo_surface_t *load_gicon(GIcon *icon) {
    static GtkIconTheme *theme;
    if (!theme) {
        theme = gtk_icon_theme_new();
        g_autofree char *name = interface ? g_settings_get_string(interface, "icon-theme") : NULL;
        if (name && *name) gtk_icon_theme_set_custom_theme(theme, name);
    }
    g_autoptr(GtkIconInfo) info = gtk_icon_theme_lookup_by_gicon(theme, icon, ICON_PX, GTK_ICON_LOOKUP_FORCE_SIZE);
    g_autoptr(GdkPixbuf) pixbuf = info ? gtk_icon_info_load_icon(info, NULL) : NULL;
    return pixbuf ? fg_ui_surface_from_pixbuf(pixbuf) : NULL;
}

static cairo_surface_t *app_icon(const FgNote *n) {
    if (!app_icons) app_icons = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)cairo_surface_destroy);
    char *key = g_strjoin("\n", n->app, n->entry ? n->entry : "", n->icon ? n->icon : "", NULL);
    if (g_hash_table_contains(app_icons, key)) {
        cairo_surface_t *known = g_hash_table_lookup(app_icons, key);
        g_free(key);
        return known;
    }
    cairo_surface_t *surface = NULL;
    g_autoptr(GDesktopAppInfo) info = app_info_for(n->app, n->entry);
    GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
    if (icon) surface = load_gicon(icon);
    if (!surface && n->icon && *n->icon) {
        g_autofree char *path = g_str_has_prefix(n->icon, "file://") ? g_filename_from_uri(n->icon, NULL, NULL) : NULL;
        const char *file = path ? path : n->icon;
        if (g_path_is_absolute(file)) {
            g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file_at_scale(file, ICON_PX, ICON_PX, TRUE, NULL);
            if (pixbuf) surface = fg_ui_surface_from_pixbuf(pixbuf);
        } else {
            g_autoptr(GIcon) named = g_themed_icon_new(file);
            surface = load_gicon(named);
        }
    }
    g_hash_table_insert(app_icons, key, surface);
    return surface;
}

/* The app's icon; without one, a small rounded tile with the app's initial, tinted from its name. */
static void app_tile(cairo_t *cr, const FgNote *n, double x, double y, double side) {
    cairo_surface_t *icon = app_icon(n);
    if (icon) {
        double w = cairo_image_surface_get_width(icon), h = cairo_image_surface_get_height(icon);
        double fit = side / MAX(w, h);
        cairo_save(cr);
        cairo_translate(cr, x + (side - w * fit) / 2, y + (side - h * fit) / 2);
        cairo_scale(cr, fit, fit);
        cairo_set_source_surface(cr, icon, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_restore(cr);
        return;
    }
    const char *app = n->app;
    static const double tints[][3] = {{0.04, 0.52, 1.0}, {0.20, 0.78, 0.35}, {1.0, 0.58, 0.0}, {0.69, 0.32, 0.87},
                                      {1.0, 0.18, 0.33}, {0.35, 0.78, 0.98}, {0.56, 0.56, 0.58}};
    const double *tint = tints[g_str_hash(app) % G_N_ELEMENTS(tints)];
    rounded(cr, x, y, side, side, side * 0.26);
    cairo_set_source_rgb(cr, tint[0], tint[1], tint[2]);
    cairo_fill(cr);
    gunichar first = g_unichar_toupper(g_utf8_get_char_validated(app, -1) > 0 ? g_utf8_get_char(app) : '?');
    char initial[8] = {0};
    g_unichar_to_utf8(first, initial);
    PangoLayout *layout = text(cr, initial, 700, side * 0.58 / text_scale, -1, 1);
    double lw = layout_width(layout), lh = layout_height(layout);
    show(cr, layout, x + (side - lw) / 2, y + (side - lh) / 2, 1);
}

static double draw_group(cairo_t *cr, const Group *g, double x, double y) {
    const double pad = 14, tw = COLUMN - 2 * pad;
    g_autofree char *when = age(g->newest->time);
    g_autofree char *count = g->count > 1 ? g_strdup_printf("%d Notifications", g->count) : NULL;
    const FgNote *n = g->newest;
    const char *title = show_content ? (*n->summary ? n->summary : n->app) : (count ? count : "Notification");
    const char *body = show_content ? n->body : NULL;
    PangoLayout *title_layout = text(cr, title, 600, 14, tw, 1);
    PangoLayout *body_layout = body && *body ? text(cr, body, 400, 13, tw, 2) : NULL;
    PangoLayout *more_layout = show_content && count ? text(cr, count, 500, 12, tw, 1) : NULL;
    double h = pad + 20 + 6 + layout_height(title_layout) + (body_layout ? layout_height(body_layout) : 0) +
               (more_layout ? layout_height(more_layout) + 2 : 0) + pad;
    int behind = MIN(g->count - 1, 2);
    for (int i = behind; i >= 1; i--) {
        rounded(cr, x + 9 * i, y + h - 14 + 6 * i, COLUMN - 18 * i, 20, 14);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.10 - 0.025 * i);
        cairo_fill(cr);
    }
    card(cr, x, y, COLUMN, h, 20);
    app_tile(cr, n, x + pad, y + pad, 20);
    PangoLayout *when_layout = text(cr, when, 400, 12, -1, 1);
    double when_w = layout_width(when_layout);
    g_autofree char *app = g_utf8_strup(n->app, -1);
    show(cr, text(cr, app, 600, 11, tw - 32 - when_w - 8, 1), x + pad + 28, y + pad + 3, 0.62);
    show(cr, when_layout, x + COLUMN - pad - when_w, y + pad + 2, 0.55);
    double ty = y + pad + 26;
    ty += show(cr, title_layout, x + pad, ty, 0.96);
    if (body_layout) ty += show(cr, body_layout, x + pad, ty, 0.8);
    if (more_layout) show(cr, more_layout, x + pad, ty + 2, 0.55);
    return h + 6 * behind;
}

static GArray *groups_now(void) {
    GArray *groups = g_array_new(FALSE, TRUE, sizeof(Group));
    GPtrArray *notes = fg_info_notes();
    for (int i = notes ? (int)notes->len - 1 : -1; i >= 0; i--) {
        FgNote *n = g_ptr_array_index(notes, i);
        Group *found = NULL;
        for (guint k = 0; k < groups->len && !found; k++) {
            Group *g = &g_array_index(groups, Group, k);
            if (g_strcmp0(g->app, n->app) == 0) found = g;
        }
        if (found) found->count++;
        else g_array_append_val(groups, ((Group){n->app, n, 1}));
    }
    return groups;
}

/* ---- avatar and password ---- */

static void draw_avatar(cairo_t *cr, double cx, double cy, double r) {
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy + 2, r, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.14);
    cairo_fill(cr);
    if (avatar) {
        cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
        paint_square(cr, avatar, cx - r, cy - r, 2 * r);
    } else {
        /* A neutral silhouette, as on a Mac without a picture. */
        cairo_save(cr);
        cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
        cairo_clip(cr);
        cairo_pattern_t *fill = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
        cairo_pattern_add_color_stop_rgb(fill, 0, 0.66, 0.67, 0.70);
        cairo_pattern_add_color_stop_rgb(fill, 1, 0.47, 0.48, 0.51);
        cairo_set_source(cr, fill);
        cairo_paint(cr);
        cairo_pattern_destroy(fill);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
        cairo_arc(cr, cx, cy - r * 0.18, r * 0.34, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_save(cr);
        cairo_translate(cr, cx, cy + r * 0.78);
        cairo_scale(cr, r * 0.68, r * 0.52);
        cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
        cairo_restore(cr);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r - 0.5, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.22);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

#define SHAKE_US 600000

/* A short left-right shake that settles, as a Mac does at a wrong password. */
static double shake_offset(void) {
    if (!shake_started) return 0;
    double t = (g_get_monotonic_time() - shake_started) / (double)SHAKE_US;
    if (t >= 1) return 0;
    return 10 * sin(t * 2 * M_PI * 3) * (1 - t) * (1 - t);
}


static void draw_spinner(cairo_t *cr, double cx, double cy, double r) {
    double turn = animations ? (g_get_monotonic_time() - checking_started) / 800000.0 * 2 * M_PI : 0;
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, 2);
    for (int i = 0; i < 8; i++) {
        double a = turn + i * M_PI / 4;
        cairo_set_source_rgba(cr, 1, 1, 1, 0.25 + 0.75 * (i / 7.0));
        cairo_move_to(cr, cx + cos(a) * r * 0.45, cy + sin(a) * r * 0.45);
        cairo_line_to(cr, cx + cos(a) * r, cy + sin(a) * r);
        cairo_stroke(cr);
    }
}

static void draw_caps_glyph(cairo_t *cr, double x, double cy) {
    cairo_set_source_rgba(cr, 1, 1, 1, 0.8);
    cairo_set_line_width(cr, 1.4);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, x + 6, cy - 6);
    cairo_line_to(cr, x + 12, cy);
    cairo_line_to(cr, x + 9, cy);
    cairo_line_to(cr, x + 9, cy + 3);
    cairo_line_to(cr, x + 3, cy + 3);
    cairo_line_to(cr, x + 3, cy);
    cairo_line_to(cr, x, cy);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_rectangle(cr, x + 3, cy + 5, 6, 1.6);
    cairo_fill(cr);
}

static double login_height(void) {
    /* Caps Lock adds a line under a refusal. */
    bool refused = failed_at && !password_length && !checking;
    return 64 + 10 + 20 + 14 + 32 + 12 + 18 + (refused && caps_lock ? 24 : 0);
}

static void draw_login(cairo_t *cr, FgView *view, double cx, double top) {
    const double r = 32;
    draw_avatar(cr, cx, top + r, r);
    double y = top + 2 * r + 10;
    PangoLayout *name = text(cr, real_name, 600, 15, 320, 1);
    y += show_shadowed(cr, name, cx - layout_width(name) / 2, y, 0.97, 0.10) + 14;
    const double fw = 232, fh = 32;
    double fx = cx - fw / 2 + shake_offset();
    rounded(cr, fx, y, fw, fh, fh / 2);
    cairo_set_source_rgba(cr, 1, 1, 1, password_length ? 0.22 : 0.16);
    cairo_fill_preserve(cr);
    if (password_length && !checking) {
        cairo_set_source_rgba(cr, accent[0], accent[1], accent[2], 0.85);
        cairo_set_line_width(cr, 1.5);
    } else {
        cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
        cairo_set_line_width(cr, 1);
    }
    cairo_stroke(cr);
    add_hit(view, fx, y, fw, fh, FG_HIT_FIELD);
    double button = fh - 8, bx = fx + fw - button / 2 - 4, by = y + fh / 2;
    if (password_length) {
        /* One dot per character, up to what fits, and a caret after them. */
        glong chars = g_utf8_strlen(password, (gssize)password_length);
        int fit = (int)((fw - 34 - button) / 11);
        int dots = (int)MIN(chars, fit);
        cairo_set_source_rgba(cr, 1, 1, 1, checking ? 0.55 : 0.96);
        for (int i = 0; i < dots; i++) {
            cairo_arc(cr, fx + 17 + i * 11, by, 3.3, 0, 2 * M_PI);
            cairo_fill(cr);
        }
        if (!checking) {
            cairo_set_source_rgba(cr, accent[0], accent[1], accent[2], 1);
            cairo_rectangle(cr, fx + 17 + dots * 11 - 2.5, by - 8, 1.6, 16);
            cairo_fill(cr);
        }
    } else if (!checking) {
        PangoLayout *placeholder = text(cr, "Enter Password", 400, 13, fw - 32, 1);
        double ph = layout_height(placeholder);
        show(cr, placeholder, fx + 15, by - ph / 2, 0.58);
    }
    if (checking) {
        draw_spinner(cr, bx, by, button / 2 - 2);
    } else if (password_length) {
        /* The round blue arrow appears once there is something to submit. */
        cairo_arc(cr, bx, by, button / 2, 0, 2 * M_PI);
        cairo_set_source_rgba(cr, accent[0], accent[1], accent[2], 1);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
        cairo_set_line_width(cr, 1.8);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_move_to(cr, bx - 5, by);
        cairo_line_to(cr, bx + 5, by);
        cairo_move_to(cr, bx + 0.5, by - 4.5);
        cairo_line_to(cr, bx + 5, by);
        cairo_line_to(cr, bx + 0.5, by + 4.5);
        cairo_stroke(cr);
        add_hit(view, bx - button / 2, by - button / 2, button, button, FG_HIT_SUBMIT);
    }
    if (layout_name) {
        /* The active layout beside the field, as the input menu on a Mac. */
        PangoLayout *layout = text(cr, layout_name, 500, 11, 130, 1);
        double lw = layout_width(layout) + 12, lh = 20;
        double lx = fx + fw + 10, ly = by - lh / 2;
        rounded(cr, lx, ly, lw, lh, 6);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
        cairo_fill(cr);
        show(cr, layout, lx + 6, ly + (lh - layout_height(layout)) / 2, 0.85);
    }
    y += fh + 12;
    const char *hint = NULL;
    bool failed_recently = failed_at && !password_length;
    if (checking) hint = NULL;
    else if (failed_recently && pam_message) hint = pam_message;
    else if (failed_recently) hint = "Incorrect password";
    if (hint) {
        /* Quiet words under the field; the shake already said it. */
        PangoLayout *layout = text(cr, hint, 500, 12.5, 320, 2);
        y += show_shadowed(cr, layout, cx - layout_width(layout) / 2, y, 0.85, 0.10) + 6;
        if (caps_lock) {
            PangoLayout *caps = text(cr, "Caps Lock is on", 500, 12.5, 300, 1);
            double cw = layout_width(caps) + 18;
            draw_caps_glyph(cr, cx - cw / 2, y + 8);
            show(cr, caps, cx - cw / 2 + 18, y, 0.85);
        }
    } else if (caps_lock) {
        PangoLayout *layout = text(cr, "Caps Lock is on", 500, 12.5, 300, 1);
        double lw = layout_width(layout) + 18;
        draw_caps_glyph(cr, cx - lw / 2, y + 8);
        show(cr, layout, cx - lw / 2 + 18, y, 0.85);
    }
}

/* ---- the whole picture ---- */

void fg_ui_draw(FgView *view, cairo_t *cr) {
    int bw = (int)lround(view->width * view->scale), bh = (int)lround(view->height * view->scale);
    if (!view->backdrop || view->backdrop_w != bw || view->backdrop_h != bh) build_backdrop(view, bw, bh);
    view->hit_count = 0;
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, view->backdrop, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, view->scale, view->scale);
    double w = view->width, h = view->height, cx = w / 2;

    draw_status(cr, w);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *date = g_date_time_format(now, "%A %-d %B");
    g_autofree char *time = g_date_time_format(now, twelve_hour ? "%-I:%M" : "%H:%M");
    double clock_px = CLAMP(h * 0.16, 72, 168) / text_scale;
    double y = CLAMP(h * 0.07, 36, 90);
    PangoLayout *date_layout = text(cr, date, 600, CLAMP(h * 0.022, 17, 24) / text_scale, -1, 1);
    y += show_shadowed(cr, date_layout, cx - layout_width(date_layout) / 2, y, 0.88, 0.12);
    PangoLayout *clock = text_in(cr, display_font, time, 600, clock_px, -1, 1);
    PangoAttrList *attributes = pango_attr_list_new();
    pango_attr_list_insert(attributes, pango_attr_letter_spacing_new((int)(-clock_px * 0.02 * PANGO_SCALE)));
    pango_attr_list_insert(attributes, pango_attr_font_features_new("tnum"));
    pango_layout_set_attributes(clock, attributes);
    pango_attr_list_unref(attributes);
    PangoRectangle ink, logical;
    pango_layout_get_pixel_extents(clock, &ink, &logical);
    /* Place the digits by their ink, so the gap below the date does not depend on the font's line spacing. */
    double clock_top = y + clock_px * 0.06 - ink.y;
    show_shadowed(cr, clock, cx - logical.width / 2.0, clock_top, 0.9, 0.12);
    y = clock_top + ink.y + ink.height;

    if (view->primary) {
        /* The picture, name and field sit in the middle of the screen (a little below it, so the clock
         * above keeps its room); the player and notifications follow underneath. */
        double login_top = MAX(h * 0.54 - (64 + 10 + 20 + 14 + 32 + 12 + 18) / 2.0, /* steady: hints do not move it */ y + CLAMP(h * 0.05, 24, 64));
        draw_login(cr, view, cx, login_top);
        y = login_top + login_height() + CLAMP(h * 0.035, 18, 40);
        double column_x = cx - COLUMN / 2;
        double room_end = h - CLAMP(h * 0.04, 18, 48);
        const FgMedia *m = show_media ? fg_info_media() : NULL;
        if (m && y + 80 <= room_end) y += draw_media(cr, view, m, column_x, y) + 10;
        if (show_notes) {
            g_autoptr(GArray) groups = groups_now();
            for (guint k = 0; k < groups->len && k < GROUPS_SHOWN; k++) {
                const Group *g = &g_array_index(groups, Group, k);
                double need = show_content ? 104 : 80;
                if (y + need > room_end) break;
                y += draw_group(cr, g, column_x, y) + 8;
            }
        }
    }
    cairo_restore(cr);
}

/* ---- input ---- */

static gboolean animate(gpointer data) {
    (void)data;
    gint64 now = g_get_monotonic_time();
    bool shaking = shake_started && now - shake_started < SHAKE_US;
    if (!shaking) shake_started = 0;
    redraw();
    if (shaking || (checking && animations)) return G_SOURCE_CONTINUE;
    animation_timer = 0;
    return G_SOURCE_REMOVE;
}

static void start_animation(void) {
    if (!animation_timer) animation_timer = g_timeout_add(16, animate, NULL);
}

static void clear_password(void) {
    explicit_bzero(password, MAX_PASSWORD + 1);
    password_length = 0;
}

static void checked(bool ok, const char *message, gpointer data) {
    (void)data;
    checking = false;
    if (ok) {
        if (fg_ui_unlock) fg_ui_unlock();
        return;
    }
    failures++;
    failed_at = g_get_monotonic_time();
    g_clear_pointer(&pam_message, g_free);
    /* PAM's own words when they say more than a plain refusal, such as an account locked after many tries. */
    if (message && *message && !strstr(message, "assword"))
        pam_message = g_strdup(message);
    if (animations) {
        shake_started = failed_at;
        start_animation();
    }
    redraw();
}

static void submit(void) {
    if (checking || !password_length) return;
    checking = true;
    checking_started = g_get_monotonic_time();
    fg_auth_check(password, password_length, checked, NULL);
    clear_password();
    if (animations) start_animation();
    redraw();
}

static void type_codepoint(uint32_t codepoint) {
    if (codepoint < 0x20 || codepoint == 0x7f) return;
    char utf8[8];
    int n = g_unichar_to_utf8(codepoint, utf8);
    if (password_length + (size_t)n > MAX_PASSWORD) return;
    memcpy(password + password_length, utf8, (size_t)n);
    password_length += (size_t)n;
    explicit_bzero(utf8, sizeof(utf8));
    failed_at = 0;
}

void fg_ui_key(xkb_keysym_t sym, uint32_t codepoint, bool ctrl) {
    switch (sym) {
    case XKB_KEY_XF86AudioPlay:
    case XKB_KEY_XF86AudioPause:
        fg_info_media_action("PlayPause");
        return;
    case XKB_KEY_XF86AudioNext:
        fg_info_media_action("Next");
        return;
    case XKB_KEY_XF86AudioPrev:
        fg_info_media_action("Previous");
        return;
    default:
        break;
    }
    if (checking) return;
    /* Dead keys and the Compose key, for passwords with accented letters. */
    if (compose && !ctrl && xkb_compose_state_feed(compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        switch (xkb_compose_state_get_status(compose)) {
        case XKB_COMPOSE_COMPOSING:
            return;
        case XKB_COMPOSE_COMPOSED: {
            char utf8[64];
            int n = xkb_compose_state_get_utf8(compose, utf8, sizeof(utf8));
            xkb_compose_state_reset(compose);
            for (const char *p = utf8; n > 0 && *p; p = g_utf8_next_char(p)) type_codepoint(g_utf8_get_char(p));
            explicit_bzero(utf8, sizeof(utf8));
            redraw();
            return;
        }
        case XKB_COMPOSE_CANCELLED:
            xkb_compose_state_reset(compose);
            return;
        default:
            break;
        }
    }
    switch (sym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_ISO_Enter:
        submit();
        return;
    case XKB_KEY_Escape:
        clear_password();
        failed_at = 0;
        redraw();
        return;
    case XKB_KEY_BackSpace:
        if (ctrl) {
            clear_password();
        } else if (password_length) {
            const char *last = g_utf8_find_prev_char(password, password + password_length);
            size_t keep = last ? (size_t)(last - password) : 0;
            explicit_bzero(password + keep, password_length - keep);
            password_length = keep;
        }
        redraw();
        return;
    default:
        break;
    }
    if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
        clear_password();
        redraw();
        return;
    }
    if (ctrl) return;
    size_t before = password_length;
    type_codepoint(codepoint);
    if (password_length != before) redraw();
}

void fg_ui_set_caps_lock(bool on) {
    if (caps_lock == on) return;
    caps_lock = on;
    redraw();
}

/* "German" for "German (no dead keys)", unless another layout of the keymap also starts with German. */
static char *short_layout(struct xkb_keymap *keymap, xkb_layout_index_t group) {
    const char *full = xkb_keymap_layout_get_name(keymap, group);
    if (!full) return NULL;
    const char *cut = strstr(full, " (");
    if (!cut) return g_strdup(full);
    g_autofree char *head = g_strndup(full, (gsize)(cut - full));
    for (xkb_layout_index_t i = 0; i < xkb_keymap_num_layouts(keymap); i++) {
        const char *other = xkb_keymap_layout_get_name(keymap, i);
        if (i != group && other && g_str_has_prefix(other, head)) return g_strdup(full);
    }
    return g_steal_pointer(&head);
}

void fg_ui_set_layout(struct xkb_keymap *keymap, xkb_layout_index_t group) {
    g_autofree char *name = keymap && xkb_keymap_num_layouts(keymap) > 1 ? short_layout(keymap, group) : NULL;
    if (g_strcmp0(name, layout_name) == 0) return;
    g_free(layout_name);
    layout_name = g_strdup(name);
    redraw();
}

void fg_ui_click(FgView *view, double x, double y) {
    for (int i = 0; i < view->hit_count; i++) {
        FgHit *hit = &view->hits[i];
        if (x < hit->x || y < hit->y || x >= hit->x + hit->w || y >= hit->y + hit->h) continue;
        switch (hit->action) {
        case FG_HIT_SUBMIT: submit(); break;
        case FG_HIT_PREVIOUS: fg_info_media_action("Previous"); break;
        case FG_HIT_PLAY: fg_info_media_action("PlayPause"); break;
        case FG_HIT_NEXT: fg_info_media_action("Next"); break;
        default: break;
        }
        return;
    }
}
