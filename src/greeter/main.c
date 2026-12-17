/* stillo-greeter: the login screen. One layer-shell window per display shows the blurred background with the
 * date and a large clock, as the lock screen does; the active display also holds the login card (users,
 * password, session), and at the top the keyboard layout, accessibility and power menus. Clicking another
 * display moves the card there.
 *
 * Logging in is a conversation with greetd: create_session, then each PAM prompt is shown and answered
 * (password, PIN, one-time code, "place your finger"), then start_session with the chosen session. Every
 * failure cancels and returns to the card; nothing here can start a session without greetd's success.
 *
 * Configuration is /etc/stillo/greeter.conf ([Greeter] group, written by Settings through
 * stillo-greeter-config); the last user and their session and layout are remembered in
 * /var/lib/stillo-greeter/state, which only ever preselects. */
#include "greeter.h"
#include <errno.h>
#include <glib-unix.h>
#include <gtk-layer-shell.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <xkbcommon/xkbregistry.h>

#ifndef STILLO_GREETER_RUN
#define STILLO_GREETER_RUN "/usr/lib/stillo/stillo-greeter-run"
#endif
#include "../core/appearance.h"
#define GROUP "Greeter"

typedef struct {
    GdkMonitor *monitor;
    GtkWidget *window, *overlay, *backdrop, *slot;
    cairo_surface_t *blurred;
    int blurred_w, blurred_h;
} Screen;

static GKeyFile *config, *state;
static char *config_path, *state_path;
static GPtrArray *users, *sessions, *screens;
static GdkPixbuf *background;
static int control_fd = -1;
static Screen *active;
static char *accent = NULL;
static gboolean twelve_hour, large_text, high_contrast, reduce_motion, light_theme;

/* The login card and the controls that travel with it between displays. */
static GtkWidget *ui, *stack, *user_box, *auth_avatar, *auth_name, *entry, *message, *spinner, *back_button;
static GtkWidget *session_button, *session_label, *session_list, *layout_button, *layout_label, *layout_list;
static GtkWidget *manual_entry, *power_button, *a11y_button, *not_listed, *preview_banner;

static FgUser *selected;    /* NULL while choosing; manual logins use manual_user */
static FgUser manual_user;
static FgSession *chosen_session;
static char **layouts;      /* xkb layout(variant) names offered */
static char *chosen_layout;
static gboolean layout_picked; /* chosen on this screen: a user's remembered layout no longer overrides it */
static gboolean greetd_ok, prompting, starting;
static char *prompt_type;
static GPid screen_reader, osk;
static guint shake_timer;
static gint64 shake_start;

/* ---- configuration and remembered state ---- */

static gboolean config_bool(const char *key, gboolean fallback) {
    g_autoptr(GError) error = NULL;
    gboolean value = g_key_file_get_boolean(config, GROUP, key, &error);
    return error ? fallback : value;
}

static char *config_string(const char *key) {
    char *value = g_key_file_get_string(config, GROUP, key, NULL);
    if (value && !*value) g_clear_pointer(&value, g_free);
    return value;
}

static char *state_get(const char *group, const char *key) {
    return g_key_file_get_string(state, group, key, NULL);
}

static void state_set(const char *group, const char *key, const char *value) {
    if (value) g_key_file_set_string(state, group, key, value);
}

static void save_state(void) {
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(state, state_path, &error)) g_message("Cannot remember the last login: %s", error->message);
}

static char *user_group(const char *name) {
    return g_strconcat("user:", name, NULL);
}

/* The system keyboard layout, as localectl stores it for X11 (and so for Wayland compositors too). */
static void system_layouts(char **layout, char **variant) {
    *layout = *variant = NULL;
    g_autofree char *text = NULL;
    if (!g_file_get_contents("/etc/X11/xorg.conf.d/00-keyboard.conf", &text, NULL, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char key[32], value[128];
        if (sscanf(lines[i], " Option \"%31[^\"]\" \"%127[^\"]\"", key, value) != 2) continue;
        if (g_str_equal(key, "XkbLayout")) *layout = g_strdup(value);
        else if (g_str_equal(key, "XkbVariant")) *variant = g_strdup(value);
    }
}

static gboolean xkb_name_ok(const char *name) {
    for (const char *c = name; c && *c; c++)
        if (!g_ascii_isalnum(*c) && *c != '_' && *c != '-' && *c != '(' && *c != ')') return FALSE;
    return name && *name;
}

static void load_layouts(void) {
    g_auto(GStrv) configured = g_key_file_get_string_list(config, GROUP, "keyboard-layouts", NULL, NULL);
    GPtrArray *list = g_ptr_array_new();
    for (int i = 0; configured && configured[i]; i++)
        if (xkb_name_ok(configured[i])) g_ptr_array_add(list, g_strdup(configured[i]));
    if (list->len == 0) {
        g_autofree char *layout = NULL, *variant = NULL;
        system_layouts(&layout, &variant);
        g_auto(GStrv) ls = g_strsplit(layout ? layout : "us", ",", -1);
        g_auto(GStrv) vs = g_strsplit(variant ? variant : "", ",", -1);
        for (int i = 0; ls[i]; i++) {
            char *name = vs[0] && i < (int)g_strv_length(vs) && *vs[i] ? g_strdup_printf("%s(%s)", ls[i], vs[i]) : g_strdup(ls[i]);
            if (xkb_name_ok(name)) g_ptr_array_add(list, name);
            else g_free(name);
        }
    }
    if (list->len == 0) g_ptr_array_add(list, g_strdup("us"));
    g_ptr_array_add(list, NULL);
    layouts = (char **)g_ptr_array_free(list, FALSE);
}

/* ---- helpers ---- */

static void split_layout(const char *name, char **layout, char **variant) {
    const char *open = strchr(name, '(');
    if (!open) { *layout = g_strdup(name); *variant = NULL; return; }
    *layout = g_strndup(name, (gsize)(open - name));
    const char *close = strchr(open, ')');
    *variant = close ? g_strndup(open + 1, (gsize)(close - open - 1)) : NULL;
}

static struct rxkb_context *layout_registry(void) {
    static struct rxkb_context *registry;
    static gboolean tried;
    if (!tried) {
        tried = TRUE;
        registry = rxkb_context_new(RXKB_CONTEXT_NO_FLAGS);
        if (registry && !rxkb_context_parse_default_ruleset(registry)) g_clear_pointer(&registry, rxkb_context_unref);
    }
    return registry;
}

static char *layout_description(const char *name) {
    struct rxkb_context *registry = layout_registry();
    g_autofree char *layout = NULL, *variant = NULL;
    split_layout(name, &layout, &variant);
    for (struct rxkb_layout *l = registry ? rxkb_layout_first(registry) : NULL; l; l = rxkb_layout_next(l)) {
        if (g_strcmp0(rxkb_layout_get_name(l), layout) == 0 && g_strcmp0(rxkb_layout_get_variant(l), variant) == 0)
            return g_strdup(rxkb_layout_get_description(l));
    }
    return g_strdup(name);
}

static char *layout_short(const char *name) {
    g_autofree char *layout = NULL, *variant = NULL;
    split_layout(name, &layout, &variant);
    return g_ascii_strup(layout, -1);
}

static void apply_layout(const char *name) {
    if (!name || !xkb_name_ok(name)) return;
    g_free(chosen_layout);
    chosen_layout = g_strdup(name);
    g_autofree char *short_name = layout_short(name);
    if (layout_label) gtk_label_set_text(GTK_LABEL(layout_label), short_name);
    if (control_fd < 0) return;
    g_autofree char *layout = NULL, *variant = NULL;
    split_layout(name, &layout, &variant);
    g_autofree char *line = g_strdup_printf("layout %s %s\n", layout, variant ? variant : "-");
    if (write(control_fd, line, strlen(line)) < 0) g_message("Cannot change the keyboard layout: %s", g_strerror(errno));
}

static void kill_child(GPid *pid) {
    if (*pid > 0) {
        kill(*pid, SIGTERM);
        g_spawn_close_pid(*pid);
    }
    *pid = 0;
}

static void child_setup(gpointer data) {
    (void)data;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}

/* Helpers start only from fixed system paths, never from $PATH. */
static GPid spawn_helper(const char *const *candidates) {
    for (int i = 0; candidates[i]; i++) {
        if (!g_file_test(candidates[i], G_FILE_TEST_IS_EXECUTABLE)) continue;
        char *argv[] = {(char *)candidates[i], NULL};
        GPid pid = 0;
        g_autoptr(GError) error = NULL;
        if (g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD, child_setup, NULL, &pid, &error)) return pid;
        g_message("Cannot start %s: %s", candidates[i], error->message);
    }
    return 0;
}

static const char *const reader_paths[] = {"/usr/bin/orca", NULL};
static const char *const osk_paths[] = {"/usr/bin/wvkbd-mobintl", "/usr/bin/wvkbd-deskintl", NULL};

static gboolean available(const char *const *paths) {
    for (int i = 0; paths[i]; i++)
        if (g_file_test(paths[i], G_FILE_TEST_IS_EXECUTABLE)) return TRUE;
    return FALSE;
}

/* ---- the background ---- */

static void box_blur(cairo_surface_t *surface, int radius) {
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface) / 4;
    guint32 *px = (guint32 *)cairo_image_surface_get_data(surface);
    guint32 *line = g_new(guint32, MAX(w, h));
    for (int pass = 0; pass < 6; pass++) {
        gboolean horizontal = pass % 2 == 0;
        int lines = horizontal ? h : w, length = horizontal ? w : h;
        for (int l = 0; l < lines; l++) {
            for (int i = 0; i < length; i++) line[i] = horizontal ? px[l * stride + i] : px[i * stride + l];
            guint32 sum[4] = {0, 0, 0, 0};
            for (int i = -radius; i <= radius; i++) {
                guint32 p = line[CLAMP(i, 0, length - 1)];
                for (int c = 0; c < 4; c++) sum[c] += (p >> (c * 8)) & 0xff;
            }
            int span = radius * 2 + 1;
            for (int i = 0; i < length; i++) {
                guint32 out = 0;
                for (int c = 0; c < 4; c++) out |= (sum[c] / span) << (c * 8);
                if (horizontal) px[l * stride + i] = out;
                else px[i * stride + l] = out;
                guint32 add = line[MIN(i + radius + 1, length - 1)], drop = line[MAX(i - radius, 0)];
                for (int c = 0; c < 4; c++) sum[c] += ((add >> (c * 8)) & 0xff) - ((drop >> (c * 8)) & 0xff);
            }
        }
    }
    g_free(line);
    cairo_surface_mark_dirty(surface);
}

static void build_blurred(Screen *screen, int bw, int bh) {
    g_clear_pointer(&screen->blurred, cairo_surface_destroy);
    int sw = MAX(bw / 10, 8), sh = MAX(bh / 10, 8);
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
    cairo_t *cr = cairo_create(small);
    cairo_set_source_rgb(cr, 0.16, 0.18, 0.22);
    cairo_paint(cr);
    if (background) {
        /* Fill: cover the display, cropping the longer side. */
        double pw = gdk_pixbuf_get_width(background), ph = gdk_pixbuf_get_height(background);
        double scale = MAX(sw / pw, sh / ph);
        cairo_translate(cr, (sw - pw * scale) / 2, (sh - ph * scale) / 2);
        cairo_scale(cr, scale, scale);
        gdk_cairo_set_source_pixbuf(cr, background, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
    }
    cairo_destroy(cr);
    box_blur(small, MAX(2, sw / 60));
    screen->blurred = cairo_image_surface_create(CAIRO_FORMAT_RGB24, bw, bh);
    cr = cairo_create(screen->blurred);
    cairo_scale(cr, (double)bw / sw, (double)bh / sh);
    cairo_set_source_surface(cr, small, 0, 0);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_identity_matrix(cr);
    /* The lock screen's cool grey veil, lighter in the light appearance. */
    double tint = light_theme ? 0.92 : 0.07, a = light_theme ? 0.55 : 1.0;
    cairo_pattern_t *veil = cairo_pattern_create_linear(0, 0, 0, bh);
    cairo_pattern_add_color_stop_rgba(veil, 0, tint, tint + 0.02, tint + 0.05, 0.50 * a);
    cairo_pattern_add_color_stop_rgba(veil, 0.45, tint, tint + 0.02, tint + 0.05, 0.28 * a);
    cairo_pattern_add_color_stop_rgba(veil, 1, tint, tint + 0.02, tint + 0.05, 0.55 * a);
    cairo_set_source(cr, veil);
    cairo_paint(cr);
    cairo_pattern_destroy(veil);
    cairo_destroy(cr);
    cairo_surface_destroy(small);
    screen->blurred_w = bw;
    screen->blurred_h = bh;
}

static PangoLayout *clock_text(cairo_t *cr, const char *text, int weight, double px) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Inter");
    pango_font_description_set_weight(font, (PangoWeight)weight);
    pango_font_description_set_absolute_size(font, px * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, text, -1);
    return layout;
}

static double show_centered(cairo_t *cr, PangoLayout *layout, double cx, double y, double alpha) {
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    double ink = light_theme && !high_contrast ? 0.08 : 1;
    cairo_set_source_rgba(cr, ink, ink, ink, alpha);
    cairo_move_to(cr, cx - w / 2.0, y);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    return h;
}

static gboolean draw_backdrop(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Screen *screen = data;
    int w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    int scale = gtk_widget_get_scale_factor(widget);
    if (!screen->blurred || screen->blurred_w != w * scale || screen->blurred_h != h * scale)
        build_blurred(screen, w * scale, h * scale);
    cairo_save(cr);
    cairo_scale(cr, 1.0 / scale, 1.0 / scale);
    cairo_set_source_surface(cr, screen->blurred, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    if (high_contrast) {
        cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
        cairo_paint(cr);
    }
    double text_scale = large_text ? 1.25 : 1;
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *date = g_date_time_format(now, "%A %-d %B");
    g_autofree char *time = g_date_time_format(now, twelve_hour ? "%-I:%M" : "%H:%M");
    double clock_px = CLAMP(h * 0.14, 64, 150);
    double y = MAX(h * 0.08, 40), cx = w / 2.0;
    y += show_centered(cr, clock_text(cr, date, 600, CLAMP(h * 0.026, 17, 26) * text_scale), cx, y, 0.9);
    PangoLayout *clock = clock_text(cr, time, 700, clock_px);
    PangoAttrList *attributes = pango_attr_list_new();
    pango_attr_list_insert(attributes, pango_attr_letter_spacing_new((int)(-clock_px * 0.03 * PANGO_SCALE)));
    pango_layout_set_attributes(clock, attributes);
    pango_attr_list_unref(attributes);
    show_centered(cr, clock, cx, y - clock_px * 0.08, 0.92);
    return FALSE;
}

static void redraw_backdrops(gboolean rebuild) {
    for (guint i = 0; screens && i < screens->len; i++) {
        Screen *screen = g_ptr_array_index(screens, i);
        if (rebuild) g_clear_pointer(&screen->blurred, cairo_surface_destroy);
        gtk_widget_queue_draw(screen->backdrop);
    }
}

static gboolean tick_clock(gpointer data);

static void schedule_clock(void) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_timeout_add_seconds(MAX(60 - g_date_time_get_second(now), 1), tick_clock, NULL);
}

static gboolean tick_clock(gpointer data) {
    (void)data;
    redraw_backdrops(FALSE);
    schedule_clock();
    return G_SOURCE_REMOVE;
}

/* ---- avatars ---- */

static gboolean draw_avatar(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    FgUser *user = g_object_get_data(G_OBJECT(widget), "user");
    GdkPixbuf *picture = g_object_get_data(G_OBJECT(widget), "picture");
    double size = MIN(gtk_widget_get_allocated_width(widget), gtk_widget_get_allocated_height(widget));
    double r = size / 2 - 1, cx = gtk_widget_get_allocated_width(widget) / 2.0, cy = gtk_widget_get_allocated_height(widget) / 2.0;
    cairo_save(cr);
    cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
    cairo_clip(cr);
    if (picture) {
        double side = MIN(gdk_pixbuf_get_width(picture), gdk_pixbuf_get_height(picture));
        cairo_translate(cr, cx - r, cy - r);
        cairo_scale(cr, 2 * r / side, 2 * r / side);
        gdk_cairo_set_source_pixbuf(cr, picture, (side - gdk_pixbuf_get_width(picture)) / 2,
                                    (side - gdk_pixbuf_get_height(picture)) / 2);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
    } else {
        cairo_pattern_t *fill = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
        cairo_pattern_add_color_stop_rgb(fill, 0, 0.62, 0.65, 0.70);
        cairo_pattern_add_color_stop_rgb(fill, 1, 0.42, 0.45, 0.50);
        cairo_set_source(cr, fill);
        cairo_paint(cr);
        cairo_pattern_destroy(fill);
        const char *name = user && user->real_name ? user->real_name : "";
        char initial[8] = {0};
        if (*name) g_unichar_to_utf8(g_unichar_toupper(g_utf8_get_char(name)), initial);
        else {
            /* A plain person outline for someone not listed. */
            cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
            cairo_arc(cr, cx, cy - r * 0.18, r * 0.32, 0, 2 * G_PI);
            cairo_fill(cr);
            cairo_arc(cr, cx, cy + r * 0.85, r * 0.62, G_PI, 2 * G_PI);
            cairo_fill(cr);
        }
        if (*initial) {
            PangoLayout *layout = clock_text(cr, initial, 600, r * 0.9);
            int w, h;
            pango_layout_get_pixel_size(layout, &w, &h);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
            cairo_move_to(cr, cx - w / 2.0, cy - h / 2.0);
            pango_cairo_show_layout(cr, layout);
            g_object_unref(layout);
        }
    }
    cairo_restore(cr);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.25);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return FALSE;
}

static GtkWidget *avatar_new(int size) {
    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_set_size_request(area, size, size);
    gtk_widget_set_halign(area, GTK_ALIGN_CENTER);
    g_signal_connect(area, "draw", G_CALLBACK(draw_avatar), NULL);
    return area;
}

static void avatar_set_user(GtkWidget *area, FgUser *user, int size) {
    g_object_set_data(G_OBJECT(area), "user", user);
    GdkPixbuf *picture = NULL;
    if (user && user->icon) picture = gdk_pixbuf_new_from_file_at_scale(user->icon, size * 2, size * 2, TRUE, NULL);
    g_object_set_data_full(G_OBJECT(area), "picture", picture, picture ? g_object_unref : NULL);
    gtk_widget_queue_draw(area);
}

/* ---- the conversation with greetd ---- */

static void begin_login(FgUser *user);
static void show_users(void);

static void set_message(const char *text, gboolean error) {
    gtk_label_set_text(GTK_LABEL(message), text ? text : "");
    GtkStyleContext *style = gtk_widget_get_style_context(message);
    if (error) gtk_style_context_add_class(style, "error");
    else gtk_style_context_remove_class(style, "error");
    gtk_widget_set_visible(message, text && *text);
}

static void set_waiting(gboolean waiting) {
    gtk_widget_set_visible(spinner, waiting);
    if (waiting) gtk_spinner_start(GTK_SPINNER(spinner));
    else gtk_spinner_stop(GTK_SPINNER(spinner));
    gtk_widget_set_sensitive(entry, !waiting && prompting);
}

static gboolean shake_step(gpointer data) {
    (void)data;
    double t = (g_get_monotonic_time() - shake_start) / 450000.0;
    if (t >= 1) {
        gtk_widget_set_margin_start(entry, 0);
        gtk_widget_set_margin_end(entry, 0);
        shake_timer = 0;
        return G_SOURCE_REMOVE;
    }
    int offset = (int)lround(10 * sin(t * 2 * G_PI * 3.5) * (1 - t));
    gtk_widget_set_margin_start(entry, MAX(offset, 0) * 2);
    gtk_widget_set_margin_end(entry, MAX(-offset, 0) * 2);
    return G_SOURCE_CONTINUE;
}

static void shake(void) {
    if (reduce_motion) return;
    shake_start = g_get_monotonic_time();
    if (!shake_timer) shake_timer = g_timeout_add(16, shake_step, NULL);
}

static const char *login_name(void) {
    return selected ? selected->name : NULL;
}

/* Clear what was typed; GTK's entry buffer wipes the text it frees. */
static void clear_entry(void) {
    gtk_entry_set_text(GTK_ENTRY(entry), "");
}

static void restart_login(const FgGreetdReply *reply, gpointer data);

static void fail_closed(const char *why) {
    /* The connection to greetd is gone or confused. Nothing can be trusted: show it and quit, so greetd starts
     * a fresh greeter. No session is started on this path. */
    prompting = FALSE;
    starting = FALSE;
    set_waiting(FALSE);
    clear_entry();
    set_message(why, TRUE);
    gtk_widget_set_sensitive(ui, FALSE);
    g_timeout_add_seconds(4, (GSourceFunc)gtk_main_quit, NULL);
}

static void save_choices(void) {
    if (!selected || selected == &manual_user) return;
    g_autofree char *group = user_group(selected->name);
    state_set(GROUP, "last-user", selected->name);
    if (chosen_session) state_set(group, "session", chosen_session->id);
    if (chosen_layout) state_set(group, "layout", chosen_layout);
    save_state();
}

static void session_started(const FgGreetdReply *reply, gpointer data) {
    (void)data;
    starting = FALSE;
    if (reply->kind == FG_GREETD_SUCCESS) {
        save_choices();
        /* greetd starts the session once the greeter has gone. */
        gtk_main_quit();
        return;
    }
    if (reply->kind == FG_GREETD_BROKEN) { fail_closed("The login service stopped answering."); return; }
    set_waiting(FALSE);
    set_message(reply->description && *reply->description ? reply->description : "The session could not be started.", TRUE);
    fg_greetd_cancel(restart_login, NULL);
}

static char *session_environment_desktop(const FgSession *s) {
    return s->desktop_names ? g_strdup(s->desktop_names) : g_strdup(s->id);
}

static void start_session(void) {
    FgSession *s = chosen_session;
    if (!s) {
        set_message("No session is installed.", TRUE);
        fg_greetd_cancel(restart_login, NULL);
        return;
    }
    starting = TRUE;
    set_waiting(TRUE);
    set_message(NULL, FALSE);
    char *command[] = {(char *)STILLO_GREETER_RUN, s->x11 ? "x11" : "wayland", s->exec, NULL};
    g_autofree char *desktop = session_environment_desktop(s);
    GPtrArray *env = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(env, g_strdup_printf("XDG_SESSION_TYPE=%s", s->x11 ? "x11" : "wayland"));
    g_ptr_array_add(env, g_strdup_printf("XDG_SESSION_DESKTOP=%s", s->id));
    g_ptr_array_add(env, g_strdup_printf("XDG_CURRENT_DESKTOP=%s", desktop));
    if (chosen_layout) {
        g_autofree char *layout = NULL, *variant = NULL;
        split_layout(chosen_layout, &layout, &variant);
        g_ptr_array_add(env, g_strdup_printf("XKB_DEFAULT_LAYOUT=%s", layout));
        if (variant) g_ptr_array_add(env, g_strdup_printf("XKB_DEFAULT_VARIANT=%s", variant));
    }
    g_ptr_array_add(env, NULL);
    fg_greetd_start_session(command, (char **)env->pdata, session_started, NULL);
    g_ptr_array_unref(env);
}

static void conversation(const FgGreetdReply *reply, gpointer data);

static void ask(const char *type, const char *text) {
    g_free(prompt_type);
    prompt_type = g_strdup(type);
    prompting = TRUE;
    set_waiting(FALSE);
    gboolean secret = g_str_equal(type, "secret");
    gtk_entry_set_visibility(GTK_ENTRY(entry), !secret);
    gtk_entry_set_input_purpose(GTK_ENTRY(entry), secret ? GTK_INPUT_PURPOSE_PASSWORD : GTK_INPUT_PURPOSE_FREE_FORM);
    /* PAM prompts read "Password: "; the field shows "Password". */
    g_autofree char *hint = g_strstrip(g_strdup(text && *text ? text : (secret ? "Password" : "")));
    if (g_str_has_suffix(hint, ":")) hint[strlen(hint) - 1] = 0;
    if (g_ascii_strcasecmp(hint, "password") == 0) {
        g_free(hint);
        hint = g_strdup("Enter Password");
    }
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), hint);
    /* GTK 3 hides the placeholder while the field has focus, so say what is asked below it too. */
    if (!gtk_widget_get_visible(message) || !*gtk_label_get_text(GTK_LABEL(message))) set_message(hint, FALSE);
    atk_object_set_name(gtk_widget_get_accessible(entry), hint);
    clear_entry();
    gtk_widget_set_sensitive(entry, TRUE);
    gtk_widget_grab_focus(entry);
}

static void conversation(const FgGreetdReply *reply, gpointer data) {
    (void)data;
    switch (reply->kind) {
    case FG_GREETD_SUCCESS:
        /* PAM is satisfied: every prompt was answered. */
        prompting = FALSE;
        start_session();
        return;
    case FG_GREETD_AUTH_MESSAGE:
        if (g_str_equal(reply->message_type, "info") || g_str_equal(reply->message_type, "error")) {
            /* "Place your finger on the reader", "Your password expires soon": show it and go on. */
            set_message(reply->message, g_str_equal(reply->message_type, "error"));
            prompting = FALSE;
            set_waiting(TRUE);
            fg_greetd_respond(NULL, conversation, NULL);
            return;
        }
        ask(reply->message_type, reply->message);
        return;
    case FG_GREETD_ERROR:
        prompting = FALSE;
        set_waiting(FALSE);
        clear_entry();
        if (g_strcmp0(reply->error_type, "auth_error") == 0) {
            set_message(selected == &manual_user ? "Incorrect user name or password." : "Incorrect password", TRUE);
            shake();
        } else {
            set_message(reply->description && *reply->description ? reply->description : "Login failed.", TRUE);
        }
        fg_greetd_cancel(restart_login, NULL);
        return;
    case FG_GREETD_BROKEN:
        fail_closed("The login service stopped answering.");
        return;
    }
}

/* After a failure the attempt is cancelled; start a new one for the same person so they can retry. */
static void restart_login(const FgGreetdReply *reply, gpointer data) {
    (void)data;
    if (reply->kind == FG_GREETD_BROKEN) { fail_closed("The login service stopped answering."); return; }
    if (selected) {
        set_waiting(TRUE);
        fg_greetd_create_session(login_name(), conversation, NULL);
    }
}

static void submit(void) {
    if (!prompting || fg_greetd_busy()) return;
    const char *text = gtk_entry_get_text(GTK_ENTRY(entry));
    prompting = FALSE;
    set_waiting(TRUE);
    set_message(NULL, FALSE);
    fg_greetd_respond(text, conversation, NULL);
    clear_entry();
}

/* ---- choosing a user ---- */

static void update_session_label(void) {
    gtk_label_set_text(GTK_LABEL(session_label), chosen_session ? chosen_session->name : "No session");
    gtk_widget_set_visible(session_button, sessions->len > 1 || !chosen_session);
}

static void pick_defaults(FgUser *user) {
    g_autofree char *group = user && user != &manual_user ? user_group(user->name) : NULL;
    g_autofree char *remembered = group ? state_get(group, "session") : NULL;
    g_autofree char *fallback = config_string("default-session");
    chosen_session = fg_sessions_find(sessions, remembered);
    if (!chosen_session && user) chosen_session = fg_sessions_find(sessions, user->session);
    if (!chosen_session) chosen_session = fg_sessions_find(sessions, fallback);
    if (!chosen_session) chosen_session = fg_sessions_find(sessions, "stillo-wayland");
    if (!chosen_session && sessions->len) chosen_session = g_ptr_array_index(sessions, 0);
    update_session_label();
    g_autofree char *layout = group ? state_get(group, "layout") : NULL;
    if (layout && !layout_picked) apply_layout(layout); /* checked by apply_layout; may be from "Other Layouts" */
}

static void created(const FgGreetdReply *reply, gpointer data) {
    conversation(reply, data);
}

static void begin_login(FgUser *user) {
    selected = user;
    avatar_set_user(auth_avatar, user == &manual_user ? NULL : user, 120);
    gtk_label_set_text(GTK_LABEL(auth_name), user->real_name);
    set_message(NULL, FALSE);
    clear_entry();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "");
    pick_defaults(user);
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "auth");
    gtk_widget_set_visible(back_button, users->len > 1 || user == &manual_user || config_bool("allow-manual-login", TRUE));
    if (!greetd_ok) {
        set_message("Preview only: the login service is not running.", TRUE);
        return;
    }
    set_waiting(TRUE);
    fg_greetd_create_session(user->name, created, NULL);
}

static void cancelled_to_list(const FgGreetdReply *reply, gpointer data) {
    (void)data;
    if (reply->kind == FG_GREETD_BROKEN) { fail_closed("The login service stopped answering."); return; }
    set_waiting(FALSE);
}

static void back_to_users(void) {
    /* While greetd is answering (or waiting for a fingerprint) the attempt cannot be cancelled yet. */
    if (starting || fg_greetd_busy()) return;
    gboolean had = selected != NULL;
    selected = NULL;
    prompting = FALSE;
    clear_entry();
    set_message(NULL, FALSE);
    if (had && greetd_ok) fg_greetd_cancel(cancelled_to_list, NULL);
    show_users();
}

static void user_clicked(GtkButton *button, gpointer data) {
    (void)button;
    if (fg_greetd_busy()) return;
    begin_login(data);
}

static void not_listed_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    if (fg_greetd_busy()) return;
    gtk_entry_set_text(GTK_ENTRY(manual_entry), "");
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "manual");
    gtk_widget_grab_focus(manual_entry);
}

static void manual_activated(GtkEntry *field, gpointer data) {
    (void)data;
    const char *name = gtk_entry_get_text(field);
    if (!*name || strlen(name) > 256 || fg_greetd_busy()) return;
    g_free(manual_user.name);
    g_free(manual_user.real_name);
    manual_user.name = g_strdup(name);
    manual_user.real_name = g_strdup(name);
    begin_login(&manual_user);
}

static GtkWidget *user_tile(FgUser *user) {
    GtkWidget *button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "user-tile");
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *avatar = avatar_new(96);
    avatar_set_user(avatar, user, 96);
    GtkWidget *name = gtk_label_new(user->real_name);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(name), 16);
    gtk_style_context_add_class(gtk_widget_get_style_context(name), "user-name");
    gtk_container_add(GTK_CONTAINER(box), avatar);
    gtk_container_add(GTK_CONTAINER(box), name);
    gtk_container_add(GTK_CONTAINER(button), box);
    atk_object_set_name(gtk_widget_get_accessible(button), user->real_name);
    g_signal_connect(button, "clicked", G_CALLBACK(user_clicked), user);
    return button;
}

static void show_users(void) {
    gboolean list = config_bool("show-user-list", TRUE) && users->len > 0 && users->len <= 12;
    if (!list) {
        not_listed_clicked(NULL, NULL);
        return;
    }
    if (users->len == 1 && !config_bool("allow-manual-login", TRUE)) {
        begin_login(g_ptr_array_index(users, 0));
        return;
    }
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "users");
    /* Focus the person who logged in last. */
    g_autofree char *last = state_get(GROUP, "last-user");
    GList *tiles = gtk_container_get_children(GTK_CONTAINER(user_box));
    for (GList *l = tiles; l; l = l->next) {
        FgUser *user = g_object_get_data(G_OBJECT(l->data), "user");
        if (user && g_strcmp0(user->name, last) == 0) gtk_widget_grab_focus(l->data);
    }
    if (tiles && !last) gtk_widget_grab_focus(tiles->data);
    g_list_free(tiles);
}

/* ---- menus ---- */

static GtkWidget *menu_button(const char *icon, const char *label, const char *accessible) {
    GtkWidget *button = gtk_menu_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "chip");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    if (icon) gtk_container_add(GTK_CONTAINER(box), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU));
    if (label) {
        GtkWidget *text = gtk_label_new(label);
        gtk_container_add(GTK_CONTAINER(box), text);
        g_object_set_data(G_OBJECT(button), "label", text);
    }
    gtk_container_add(GTK_CONTAINER(button), box);
    atk_object_set_name(gtk_widget_get_accessible(button), accessible);
    gtk_widget_set_tooltip_text(button, accessible);
    GtkWidget *popover = gtk_popover_new(button);
    gtk_style_context_add_class(gtk_widget_get_style_context(popover), "greeter-menu");
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(button), popover);
    return button;
}

static GtkWidget *popover_box(GtkWidget *button) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_container_set_border_width(GTK_CONTAINER(box), 6);
    gtk_container_add(GTK_CONTAINER(gtk_menu_button_get_popover(GTK_MENU_BUTTON(button))), box);
    return box;
}

static GtkWidget *menu_item(GtkWidget *box, const char *icon, const char *text, GCallback callback, gpointer data) {
    GtkWidget *button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "menu-item");
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    if (icon) gtk_container_add(GTK_CONTAINER(row), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU));
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_container_add(GTK_CONTAINER(row), label);
    gtk_container_add(GTK_CONTAINER(button), row);
    g_signal_connect(button, "clicked", callback, data);
    gtk_container_add(GTK_CONTAINER(box), button);
    return button;
}

static void close_popover(GtkWidget *item) {
    GtkWidget *popover = gtk_widget_get_ancestor(item, GTK_TYPE_POPOVER);
    if (popover) gtk_popover_popdown(GTK_POPOVER(popover));
}

static void session_chosen(GtkButton *button, gpointer data) {
    chosen_session = data;
    update_session_label();
    close_popover(GTK_WIDGET(button));
    if (prompting) gtk_widget_grab_focus(entry);
}

static void layout_chosen(GtkButton *button, gpointer data) {
    layout_picked = TRUE;
    apply_layout(data);
    close_popover(GTK_WIDGET(button));
    if (prompting) gtk_widget_grab_focus(entry);
}

/* "Other Layouts": every layout the xkb registry knows, filtered by a search field, for a keyboard that
 * Settings does not list (a guest's, or a Mac keyboard on a fresh install). */
static GtkWidget *other_search, *other_list;

static void other_chosen(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box; (void)data;
    const char *name = g_object_get_data(G_OBJECT(row), "layout");
    layout_picked = TRUE;
    apply_layout(name);
    close_popover(GTK_WIDGET(row));
    if (prompting) gtk_widget_grab_focus(entry);
}

static gboolean other_filter(GtkListBoxRow *row, gpointer data) {
    (void)data;
    const char *query = gtk_entry_get_text(GTK_ENTRY(other_search));
    if (!*query) return TRUE;
    const char *haystack = g_object_get_data(G_OBJECT(row), "search");
    if (!haystack) return FALSE;
    /* Every word must match somewhere: "german mac" finds "German (Macintosh)". */
    g_autofree char *needle = g_utf8_casefold(query, -1);
    g_auto(GStrv) words = g_strsplit_set(needle, " ()", -1);
    for (int i = 0; words[i]; i++)
        if (*words[i] && !strstr(haystack, words[i])) return FALSE;
    return TRUE;
}

static void other_search_changed(GtkSearchEntry *search, gpointer data) {
    (void)search; (void)data;
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(other_list));
}

static void other_activate(GtkEntry *search, gpointer data) {
    (void)search; (void)data;
    /* Enter picks the first match. */
    for (int i = 0;; i++) {
        GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(other_list), i);
        if (!row) return;
        if (gtk_widget_get_child_visible(GTK_WIDGET(row))) { other_chosen(NULL, row, NULL); return; }
    }
}

static gboolean other_focus(gpointer data) {
    (void)data;
    gtk_entry_set_text(GTK_ENTRY(other_search), "");
    gtk_widget_grab_focus(other_search);
    return G_SOURCE_REMOVE;
}

static void other_popover_shown(void) {
    g_idle_add(other_focus, NULL);
}

static void add_other_layouts(GtkWidget *box) {
    struct rxkb_context *registry = layout_registry();
    if (!registry) return;
    gtk_container_add(GTK_CONTAINER(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    other_search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(other_search), "Other Layouts");
    gtk_style_context_add_class(gtk_widget_get_style_context(other_search), "layout-search");
    atk_object_set_name(gtk_widget_get_accessible(other_search), "Search keyboard layouts");
    g_signal_connect(other_search, "search-changed", G_CALLBACK(other_search_changed), NULL);
    g_signal_connect(other_search, "activate", G_CALLBACK(other_activate), NULL);
    gtk_container_add(GTK_CONTAINER(box), other_search);
    GtkWidget *scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroller), 240);
    gtk_widget_set_size_request(scroller, 280, -1);
    other_list = gtk_list_box_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(other_list), "layout-list");
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(other_list), TRUE);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(other_list), other_filter, NULL, NULL);
    g_signal_connect(other_list, "row-activated", G_CALLBACK(other_chosen), NULL);
    for (struct rxkb_layout *l = rxkb_layout_first(registry); l; l = rxkb_layout_next(l)) {
        const char *layout = rxkb_layout_get_name(l), *variant = rxkb_layout_get_variant(l);
        const char *description = rxkb_layout_get_description(l);
        if (!layout || !description) continue;
        char *name = variant && *variant ? g_strdup_printf("%s(%s)", layout, variant) : g_strdup(layout);
        if (!xkb_name_ok(name)) { g_free(name); continue; }
        GtkWidget *label = gtk_label_new(description);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
        gtk_widget_set_tooltip_text(label, description);
        GtkWidget *row = gtk_list_box_row_new();
        gtk_container_add(GTK_CONTAINER(row), label);
        g_object_set_data_full(G_OBJECT(row), "layout", name, g_free);
        g_autofree char *search = g_strdup_printf("%s %s", description, name);
        g_object_set_data_full(G_OBJECT(row), "search", g_utf8_casefold(search, -1), g_free);
        gtk_container_add(GTK_CONTAINER(other_list), row);
    }
    gtk_container_add(GTK_CONTAINER(scroller), other_list);
    gtk_container_add(GTK_CONTAINER(box), scroller);
    /* Typing right away searches; arrow keys still reach the rows. */
    GtkWidget *popover = gtk_widget_get_ancestor(box, GTK_TYPE_POPOVER);
    if (popover) g_signal_connect_swapped(popover, "show", G_CALLBACK(other_popover_shown), NULL);
}

/* The system bus, held for the greeter's lifetime. A connection dropped right after an asynchronous call is
 * closed before the call leaves, which is why the power menu once did nothing. */
static GDBusConnection *system_bus(void) {
    static GDBusConnection *bus;
    if (!bus) {
        g_autoptr(GError) error = NULL;
        bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
        if (!bus) g_message("No system bus: %s", error->message);
    }
    return bus;
}

static void power_done(GObject *source, GAsyncResult *result, gpointer data) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply) return;
    g_message("%s refused: %s", (const char *)data, error->message);
    set_message(g_str_equal(data, "Suspend") ? "This computer cannot sleep right now."
                : g_str_equal(data, "Reboot") ? "This computer cannot restart right now."
                : "This computer cannot shut down right now.", TRUE);
}

static void power_call(GtkButton *button, gpointer data) {
    close_popover(GTK_WIDGET(button));
    GDBusConnection *bus = system_bus();
    if (!bus) return;
    g_dbus_connection_call(bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                           data, g_variant_new("(b)", FALSE), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, power_done, data);
}

static gboolean can(const char *method) {
    GDBusConnection *bus = system_bus();
    if (!bus) return FALSE;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", method, NULL,
        G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 1500, NULL, NULL);
    const char *answer = NULL;
    if (reply) g_variant_get(reply, "(&s)", &answer);
    return g_strcmp0(answer, "yes") == 0;
}

static void apply_appearance(void);

static void toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec;
    gboolean on = gtk_switch_get_active(toggle);
    const char *what = data;
    if (g_str_equal(what, "large-text")) large_text = on;
    else if (g_str_equal(what, "high-contrast")) high_contrast = on;
    else if (g_str_equal(what, "reduce-motion")) reduce_motion = on;
    else if (g_str_equal(what, "screen-reader")) {
        if (on && !screen_reader) screen_reader = spawn_helper(reader_paths);
        else if (!on) kill_child(&screen_reader);
    } else if (g_str_equal(what, "on-screen-keyboard")) {
        if (on && !osk) osk = spawn_helper(osk_paths);
        else if (!on) kill_child(&osk);
    }
    apply_appearance();
}

static void switch_row(GtkWidget *box, const char *title, const char *key, gboolean on) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "switch-row");
    GtkWidget *label = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_hexpand(label, TRUE);
    GtkWidget *toggle = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(toggle), on);
    atk_object_set_name(gtk_widget_get_accessible(toggle), title);
    g_signal_connect(toggle, "notify::active", G_CALLBACK(toggled), (gpointer)key);
    gtk_container_add(GTK_CONTAINER(row), label);
    gtk_container_add(GTK_CONTAINER(row), toggle);
    gtk_container_add(GTK_CONTAINER(box), row);
}

/* ---- style ---- */

static GtkCssProvider *css;

static void apply_appearance(void) {
    g_autoptr(GString) text = g_string_new(NULL);
    g_string_append_printf(text, "@define-color accent %s;\n", accent ? accent : "#0a84ff");
    g_string_append_printf(text, "@define-color ink %s;\n", light_theme && !high_contrast ? "#15181c" : "#ffffff");
    g_string_append(text,
        ".greeter-ui, .greeter-ui label { color: @ink; font-family: Inter, sans-serif; }\n"
        ".greeter-ui label { text-shadow: none; }\n"
        ".hostname { font-weight: 600; font-size: 13px; opacity: 0.85; }\n"
        ".chip { background: rgba(158,168,184,0.22); border: 1px solid rgba(255,255,255,0.10); border-radius: 999px;"
        "  padding: 4px 12px; min-height: 26px; box-shadow: none; color: @ink; background-image: none; }\n"
        ".chip:hover, .chip:checked { background: rgba(158,168,184,0.36); }\n"
        ".chip label, .chip image { color: @ink; font-weight: 600; font-size: 13px; }\n"
        ".user-tile { background: transparent; border: none; border-radius: 22px; padding: 12px 14px; box-shadow: none; background-image: none; }\n"
        ".user-tile:hover, .user-tile:focus { background: rgba(158,168,184,0.24); }\n"
        ".user-name { font-size: 15px; font-weight: 600; }\n"
        ".auth-name { font-size: 20px; font-weight: 600; }\n"
        "entry.field { background: rgba(158,168,184,0.30); color: @ink; border: 1px solid rgba(255,255,255,0.18);"
        "  border-radius: 18px; min-height: 36px; padding: 0 14px; caret-color: @accent; font-size: 14px; box-shadow: none; background-image: none; }\n"
        "entry.field:focus { border-color: alpha(@accent, 0.9); box-shadow: 0 0 0 3px alpha(@accent, 0.35); }\n"
        "entry.field image { color: @ink; }\n"
        "entry.field placeholder, entry.field .placeholder { color: alpha(@ink, 0.6); }\n"
        ".message { font-size: 13px; font-weight: 500; }\n"
        ".message.error { color: alpha(@ink, 0.85); }\n" /* quiet, as on the lock screen: the shake says it */
        ".link { background: transparent; border: none; box-shadow: none; background-image: none; color: alpha(@ink, 0.8); font-size: 13px; padding: 4px 10px; border-radius: 999px; }\n"
        ".link label { color: alpha(@ink, 0.8); }\n"
        ".link:hover { background: rgba(158,168,184,0.22); }\n"
        ".banner { background: rgba(255,159,10,0.85); color: #1b1b1b; border-radius: 999px; padding: 4px 14px; font-weight: 600; }\n"
        ".banner label { color: #1b1b1b; }\n"
        "popover.greeter-menu { background: rgba(36,40,47,0.96); border: 1px solid rgba(255,255,255,0.10); border-radius: 14px; color: white; }\n"
        "popover.greeter-menu label { color: white; }\n"
        ".menu-item { background: transparent; border: none; box-shadow: none; background-image: none; border-radius: 8px; padding: 6px 10px; }\n"
        ".menu-item:hover { background: @accent; }\n"
        ".menu-item image, .menu-item label { color: white; }\n"
        "popover.greeter-menu separator { background: rgba(255,255,255,0.10); margin: 4px 6px; min-height: 1px; }\n"
        "entry.layout-search { background: rgba(255,255,255,0.08); color: white; border: 1px solid rgba(255,255,255,0.10);"
        "  border-radius: 8px; min-height: 30px; margin: 4px 4px 2px; box-shadow: none; background-image: none; }\n"
        "entry.layout-search:focus { border-color: alpha(@accent, 0.9); }\n"
        "entry.layout-search image { color: alpha(white, 0.6); }\n"
        "list.layout-list { background: transparent; }\n"
        "list.layout-list row { padding: 6px 10px; border-radius: 8px; color: white; }\n"
        "list.layout-list row:hover, list.layout-list row:selected { background: @accent; }\n"
        ".switch-row { padding: 6px 10px; }\n"
        "switch:checked { background: @accent; }\n");
    if (large_text)
        g_string_append(text,
            ".greeter-ui label, .greeter-ui entry, popover.greeter-menu label { font-size: 18px; }\n"
            ".greeter-ui label.auth-name { font-size: 26px; } .greeter-ui label.user-name { font-size: 19px; }\n"
            "entry.field { min-height: 46px; }\n");
    if (high_contrast)
        g_string_append(text,
            ".chip, entry.field, .user-tile:hover, .user-tile:focus { background: black; border: 2px solid white; }\n"
            "entry.field:focus, .user-tile:focus, .chip:focus { border-color: #ffd60a; box-shadow: 0 0 0 3px #ffd60a; }\n"
            ".greeter-ui label { color: white; }\n"
            "popover.greeter-menu { background: black; border: 2px solid white; }\n");
    gtk_css_provider_load_from_data(css, text->str, -1, NULL);
    redraw_backdrops(TRUE);
}

/* ---- building the card ---- */

static gboolean entry_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget; (void)data;
    if (event->keyval == GDK_KEY_Escape) { back_to_users(); return TRUE; }
    return FALSE;
}

static gboolean manual_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget; (void)data;
    if (event->keyval == GDK_KEY_Escape && users->len && config_bool("show-user-list", TRUE)) { show_users(); return TRUE; }
    return FALSE;
}

static void caps_changed(GdkKeymap *keymap, gpointer data) {
    (void)data;
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(entry), GTK_ENTRY_ICON_PRIMARY,
                                      gdk_keymap_get_caps_lock_state(keymap) ? "dialog-warning-symbolic" : NULL);
    gtk_entry_set_icon_tooltip_text(GTK_ENTRY(entry), GTK_ENTRY_ICON_PRIMARY,
                                    gdk_keymap_get_caps_lock_state(keymap) ? "Caps Lock is on" : NULL);
}

static void entry_icon(GtkEntry *field, GtkEntryIconPosition position, GdkEvent *event, gpointer data) {
    (void)field; (void)event; (void)data;
    if (position == GTK_ENTRY_ICON_SECONDARY) submit();
}

static GtkWidget *build_ui(void) {
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(root), "greeter-ui");

    /* Top row: the logo and host name, then keyboard layout, accessibility and power. */
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(top, 18);
    gtk_widget_set_margin_end(top, 18);
    gtk_widget_set_margin_top(top, 14);
    g_autofree char *logo_path = config_string("logo");
    if (!logo_path) logo_path = g_strdup("/usr/share/icons/hicolor/scalable/apps/stillo.svg");
    g_autoptr(GdkPixbuf) logo = gdk_pixbuf_new_from_file_at_scale(logo_path, 22, 22, TRUE, NULL);
    if (logo) gtk_container_add(GTK_CONTAINER(top), gtk_image_new_from_pixbuf(logo));
    GtkWidget *host = gtk_label_new(g_get_host_name());
    gtk_style_context_add_class(gtk_widget_get_style_context(host), "hostname");
    gtk_container_add(GTK_CONTAINER(top), host);
    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_container_add(GTK_CONTAINER(top), spacer);

    g_autofree char *first = layout_short(layouts[0]);
    layout_button = menu_button("input-keyboard-symbolic", first, "Keyboard layout");
    layout_label = g_object_get_data(G_OBJECT(layout_button), "label");
    layout_list = popover_box(layout_button);
    for (int i = 0; layouts[i]; i++) {
        g_autofree char *description = layout_description(layouts[i]);
        menu_item(layout_list, NULL, description, G_CALLBACK(layout_chosen), layouts[i]);
    }
    add_other_layouts(layout_list);
    gtk_widget_show_all(layout_list);
    gtk_container_add(GTK_CONTAINER(top), layout_button);

    a11y_button = menu_button("preferences-desktop-accessibility-symbolic", NULL, "Accessibility");
    GtkWidget *a11y = popover_box(a11y_button);
    switch_row(a11y, "Larger Text", "large-text", large_text);
    switch_row(a11y, "High Contrast", "high-contrast", high_contrast);
    switch_row(a11y, "Reduce Motion", "reduce-motion", reduce_motion);
    if (available(reader_paths)) switch_row(a11y, "Screen Reader", "screen-reader", screen_reader > 0);
    if (available(osk_paths)) switch_row(a11y, "On-Screen Keyboard", "on-screen-keyboard", osk > 0);
    gtk_widget_show_all(a11y);
    gtk_container_add(GTK_CONTAINER(top), a11y_button);

    power_button = menu_button("system-shutdown-symbolic", NULL, "Power");
    GtkWidget *power = popover_box(power_button);
    gboolean any = FALSE;
    if (can("CanSuspend")) { menu_item(power, "weather-clear-night-symbolic", "Sleep", G_CALLBACK(power_call), "Suspend"); any = TRUE; }
    if (can("CanReboot")) { menu_item(power, "view-refresh-symbolic", "Restart", G_CALLBACK(power_call), "Reboot"); any = TRUE; }
    if (can("CanPowerOff")) { menu_item(power, "system-shutdown-symbolic", "Shut Down", G_CALLBACK(power_call), "PowerOff"); any = TRUE; }
    gtk_widget_show_all(power);
    gtk_container_add(GTK_CONTAINER(top), power_button);
    gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(power_button)));
    gtk_widget_set_no_show_all(power_button, TRUE);
    gtk_widget_set_visible(power_button, any && config_bool("show-power-menu", TRUE));
    gtk_container_add(GTK_CONTAINER(root), top);

    preview_banner = gtk_label_new("Preview: not started by greetd");
    gtk_style_context_add_class(gtk_widget_get_style_context(preview_banner), "banner");
    gtk_widget_set_halign(preview_banner, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(preview_banner, 8);
    gtk_widget_set_no_show_all(preview_banner, TRUE);
    gtk_container_add(GTK_CONTAINER(root), preview_banner);

    GtkWidget *fill = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(fill, TRUE);
    gtk_container_add(GTK_CONTAINER(root), fill);

    /* The card in the middle of the display, as on the lock screen. Pages share one height, so the
     * picture and field stay put when the user list turns into the password prompt. */
    stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), reduce_motion ? GTK_STACK_TRANSITION_TYPE_NONE : GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_vhomogeneous(GTK_STACK(stack), TRUE);
    gtk_widget_set_halign(stack, GTK_ALIGN_CENTER);

    GtkWidget *users_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    user_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18);
    gtk_widget_set_halign(user_box, GTK_ALIGN_CENTER);
    for (guint i = 0; i < users->len; i++) {
        GtkWidget *tile = user_tile(g_ptr_array_index(users, i));
        g_object_set_data(G_OBJECT(tile), "user", g_ptr_array_index(users, i));
        gtk_container_add(GTK_CONTAINER(user_box), tile);
    }
    gtk_container_add(GTK_CONTAINER(users_page), user_box);
    not_listed = gtk_button_new_with_label("Not listed?");
    gtk_style_context_add_class(gtk_widget_get_style_context(not_listed), "link");
    gtk_widget_set_halign(not_listed, GTK_ALIGN_CENTER);
    g_signal_connect(not_listed, "clicked", G_CALLBACK(not_listed_clicked), NULL);
    gtk_widget_set_no_show_all(not_listed, TRUE);
    gtk_widget_set_visible(not_listed, config_bool("allow-manual-login", TRUE));
    gtk_container_add(GTK_CONTAINER(users_page), not_listed);
    gtk_stack_add_named(GTK_STACK(stack), users_page, "users");

    GtkWidget *manual_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    GtkWidget *manual_avatar = avatar_new(120);
    gtk_container_add(GTK_CONTAINER(manual_page), manual_avatar);
    manual_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(manual_entry), "User Name");
    gtk_entry_set_width_chars(GTK_ENTRY(manual_entry), 24);
    gtk_style_context_add_class(gtk_widget_get_style_context(manual_entry), "field");
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(manual_entry), GTK_ENTRY_ICON_SECONDARY, "go-next-symbolic");
    atk_object_set_name(gtk_widget_get_accessible(manual_entry), "User name");
    g_signal_connect(manual_entry, "activate", G_CALLBACK(manual_activated), NULL);
    g_signal_connect_swapped(manual_entry, "icon-press", G_CALLBACK(manual_activated), manual_entry);
    g_signal_connect(manual_entry, "key-press-event", G_CALLBACK(manual_key), NULL);
    gtk_container_add(GTK_CONTAINER(manual_page), manual_entry);
    gtk_stack_add_named(GTK_STACK(stack), manual_page, "manual");

    GtkWidget *auth = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    auth_avatar = avatar_new(120);
    gtk_container_add(GTK_CONTAINER(auth), auth_avatar);
    auth_name = gtk_label_new("");
    gtk_style_context_add_class(gtk_widget_get_style_context(auth_name), "auth-name");
    gtk_container_add(GTK_CONTAINER(auth), auth_name);
    entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 24);
    gtk_widget_set_halign(entry, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(entry), "field");
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "go-next-symbolic");
    gtk_entry_set_icon_tooltip_text(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "Log In");
    g_signal_connect_swapped(entry, "activate", G_CALLBACK(submit), NULL);
    g_signal_connect(entry, "icon-press", G_CALLBACK(entry_icon), NULL);
    g_signal_connect(entry, "key-press-event", G_CALLBACK(entry_key), NULL);
    gtk_container_add(GTK_CONTAINER(auth), entry);
    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(status, GTK_ALIGN_CENTER);
    spinner = gtk_spinner_new();
    gtk_widget_set_no_show_all(spinner, TRUE);
    message = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(message), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(message), 40);
    gtk_label_set_justify(GTK_LABEL(message), GTK_JUSTIFY_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(message), "message");
    gtk_widget_set_no_show_all(message, TRUE);
    /* Screen readers announce PAM's messages as they arrive. */
    atk_object_set_role(gtk_widget_get_accessible(message), ATK_ROLE_NOTIFICATION);
    gtk_container_add(GTK_CONTAINER(status), spinner);
    gtk_container_add(GTK_CONTAINER(status), message);
    gtk_container_add(GTK_CONTAINER(auth), status);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
    back_button = gtk_button_new();
    GtkWidget *back_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_container_add(GTK_CONTAINER(back_row), gtk_image_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_MENU));
    gtk_container_add(GTK_CONTAINER(back_row), gtk_label_new("Other Users"));
    gtk_container_add(GTK_CONTAINER(back_button), back_row);
    gtk_style_context_add_class(gtk_widget_get_style_context(back_button), "link");
    g_signal_connect_swapped(back_button, "clicked", G_CALLBACK(back_to_users), NULL);
    gtk_widget_set_no_show_all(back_button, TRUE);
    gtk_widget_show_all(back_row);
    gtk_container_add(GTK_CONTAINER(row), back_button);
    session_button = menu_button("view-grid-symbolic", "", "Session");
    session_label = g_object_get_data(G_OBJECT(session_button), "label");
    session_list = popover_box(session_button);
    for (guint i = 0; i < sessions->len; i++) {
        FgSession *s = g_ptr_array_index(sessions, i);
        menu_item(session_list, NULL, s->name, G_CALLBACK(session_chosen), s);
    }
    gtk_widget_show_all(session_list);
    gtk_widget_set_no_show_all(session_button, TRUE);
    gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(session_button)));
    gtk_container_add(GTK_CONTAINER(row), session_button);
    gtk_container_add(GTK_CONTAINER(auth), row);
    gtk_stack_add_named(GTK_STACK(stack), auth, "auth");
    gtk_widget_set_valign(users_page, GTK_ALIGN_START);
    gtk_widget_set_valign(manual_page, GTK_ALIGN_START);
    gtk_widget_set_valign(auth, GTK_ALIGN_START);
    gtk_container_add(GTK_CONTAINER(root), stack);
    /* The space under the card a little larger than above it (the top bar and clock take the top). */
    GtkWidget *below = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(below, TRUE);
    gtk_container_add(GTK_CONTAINER(root), below);

    GdkKeymap *keymap = gdk_keymap_get_for_display(gdk_display_get_default());
    g_signal_connect(keymap, "state-changed", G_CALLBACK(caps_changed), NULL);
    gtk_widget_show_all(root);
    return root;
}

/* ---- displays ---- */

static void make_active(Screen *screen) {
    if (active == screen) return;
    /* The card is owned by this file (ref_sink in main), so moving it never destroys it. */
    if (active) {
        gtk_layer_set_keyboard_mode(GTK_WINDOW(active->window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_container_remove(GTK_CONTAINER(active->slot), ui);
        /* An empty slot lets clicks through to the background, which moves the card here. */
        gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(active->overlay), active->slot, TRUE);
    }
    active = screen;
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(screen->overlay), screen->slot, FALSE);
    gtk_container_add(GTK_CONTAINER(screen->slot), ui);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(screen->window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    if (prompting) gtk_widget_grab_focus(entry);
}

static gboolean backdrop_clicked(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)widget; (void)event;
    make_active(data);
    return FALSE;
}

static void screen_free(Screen *screen) {
    if (screen == active) {
        gtk_container_remove(GTK_CONTAINER(screen->slot), ui);
        active = NULL;
    }
    g_clear_pointer(&screen->blurred, cairo_surface_destroy);
    gtk_widget_destroy(screen->window);
    g_free(screen);
}

static Screen *screen_new(GdkMonitor *monitor) {
    Screen *screen = g_new0(Screen, 1);
    screen->monitor = monitor;
    screen->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(screen->window), "Login");
    gtk_layer_init_for_window(GTK_WINDOW(screen->window));
    gtk_layer_set_namespace(GTK_WINDOW(screen->window), "stillo-greeter");
    gtk_layer_set_layer(GTK_WINDOW(screen->window), GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_monitor(GTK_WINDOW(screen->window), monitor);
    for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; edge++)
        gtk_layer_set_anchor(GTK_WINDOW(screen->window), edge, TRUE);
    gtk_layer_set_exclusive_zone(GTK_WINDOW(screen->window), -1);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(screen->window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    screen->overlay = gtk_overlay_new();
    GtkWidget *events = gtk_event_box_new();
    screen->backdrop = gtk_drawing_area_new();
    g_signal_connect(screen->backdrop, "draw", G_CALLBACK(draw_backdrop), screen);
    gtk_container_add(GTK_CONTAINER(events), screen->backdrop);
    g_signal_connect(events, "button-press-event", G_CALLBACK(backdrop_clicked), screen);
    gtk_container_add(GTK_CONTAINER(screen->overlay), events);
    screen->slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(screen->slot, TRUE);
    gtk_widget_set_vexpand(screen->slot, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(screen->overlay), screen->slot);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(screen->overlay), screen->slot, TRUE);
    gtk_container_add(GTK_CONTAINER(screen->window), screen->overlay);
    gtk_widget_show_all(screen->window);
    return screen;
}

/* The compositor names the display that should hold the card (displays.conf "primary", else the first). */
static void rebuild_screens(void) {
    if (screens) g_ptr_array_set_size(screens, 0);
    else screens = g_ptr_array_new_with_free_func((GDestroyNotify)screen_free);
    GdkDisplay *display = gdk_display_get_default();
    int count = gdk_display_get_n_monitors(display);
    for (int i = 0; i < count; i++) g_ptr_array_add(screens, screen_new(gdk_display_get_monitor(display, i)));
    if (!screens->len) return;
    const char *wanted = g_getenv("STILLO_GREETER_PRIMARY");
    int index = wanted ? atoi(wanted) : 0;
    if (index < 0 || index >= (int)screens->len) index = 0;
    make_active(g_ptr_array_index(screens, index));
}

static gboolean rebuild_later(gpointer data) {
    (void)data;
    rebuild_screens();
    return G_SOURCE_REMOVE;
}

static void monitors_changed(GdkDisplay *display, GdkMonitor *monitor, gpointer data) {
    (void)display; (void)monitor; (void)data;
    g_idle_add(rebuild_later, NULL);
}

/* ---- start ---- */

static void load_background(void) {
    g_autofree char *path = config_string("background");
    const char *fallback = fg_default_wallpaper(!light_theme);
    background = gdk_pixbuf_new_from_file_at_scale(path ? path : fallback, 1280, 1280, TRUE, NULL);
    if (!background && path) background = gdk_pixbuf_new_from_file_at_scale(fallback, 1280, 1280, TRUE, NULL);
}

static gboolean on_terminate(gpointer data) {
    (void)data;
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
    /* Nothing typed here may end up in a core dump. */
    prctl(PR_SET_DUMPABLE, 0);
    gtk_init(&argc, &argv);
    config_path = g_strdup(g_getenv("STILLO_GREETER_CONFIG") ? g_getenv("STILLO_GREETER_CONFIG") : "/etc/stillo/greeter.conf");
    const char *state_dir = g_getenv("STILLO_GREETER_STATE_DIR") ? g_getenv("STILLO_GREETER_STATE_DIR") : "/var/lib/stillo-greeter";
    state_path = g_build_filename(state_dir, "state", NULL);
    config = g_key_file_new();
    g_key_file_load_from_file(config, config_path, G_KEY_FILE_NONE, NULL);
    state = g_key_file_new();
    g_key_file_load_from_file(state, state_path, G_KEY_FILE_NONE, NULL);
    const char *fd = g_getenv("STILLO_GREETER_CONTROL_FD");
    if (fd) control_fd = atoi(fd);

    g_autofree char *appearance = config_string("appearance");
    light_theme = g_strcmp0(appearance, "light") == 0;
    g_autofree char *clock = config_string("clock-format");
    twelve_hour = g_strcmp0(clock, "12h") == 0;
    large_text = config_bool("large-text", FALSE);
    high_contrast = config_bool("high-contrast", FALSE);
    reduce_motion = config_bool("reduce-motion", FALSE);
    accent = config_string("accent");
    if (accent) {
        GdkRGBA check;
        if (!gdk_rgba_parse(&check, accent) || strpbrk(accent, ";{}")) g_clear_pointer(&accent, g_free);
    }

    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", !light_theme,
                 "gtk-icon-theme-name", STILLO_UBUNTU_THEME ? fg_icon_theme(light_theme) : "Papirus-Dark",
                 "gtk-font-name", STILLO_UBUNTU_THEME ? "Ubuntu Sans 11" : "Inter 11", NULL);
    css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    load_background();
    g_auto(GStrv) hidden = g_key_file_get_string_list(config, GROUP, "hidden-users", NULL, NULL);
    users = fg_users_load(hidden);
    sessions = fg_sessions_load();
    load_layouts();

    g_autoptr(GError) error = NULL;
    greetd_ok = fg_greetd_connect(&error);
    if (!greetd_ok) g_message("Not connected to greetd (%s): showing a preview that cannot log in", error->message);

    ui = build_ui();
    g_object_ref_sink(ui);
    gtk_widget_set_visible(preview_banner, !greetd_ok);
    apply_appearance();
    apply_layout(layouts[0]);
    rebuild_screens();
    GdkDisplay *display = gdk_display_get_default();
    g_signal_connect(display, "monitor-added", G_CALLBACK(monitors_changed), NULL);
    g_signal_connect(display, "monitor-removed", G_CALLBACK(monitors_changed), NULL);
    show_users();
    if (config_bool("screen-reader", FALSE)) screen_reader = spawn_helper(reader_paths);
    schedule_clock();
    g_unix_signal_add(SIGTERM, on_terminate, NULL);
    g_unix_signal_add(SIGINT, on_terminate, NULL);
    gtk_main();
    kill_child(&screen_reader);
    kill_child(&osk);
    return 0;
}
