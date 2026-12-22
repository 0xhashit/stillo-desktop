/* stillo-share-picker: chooses the window or screen an app may record.
 * xdg-desktop-portal-wlr runs it as its dmenu-style chooser: one choice per line on stdin, "Monitor: NAME
 * DESCRIPTION" or "Window: TITLE (IDENTIFIER)". The chosen line is printed unchanged; cancelling prints
 * nothing and exits 1, which refuses the share. Windows and screens are shown as live thumbnails. */
#include "../core/palette.h"
#include "thumbs.h"
#include <gio/gdesktopappinfo.h>
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif
#include <stdio.h>
#include <string.h>

#define TILE_W 232
#define TILE_H 144

typedef enum { KIND_WINDOW, KIND_SCREEN, KIND_OTHER } Kind;

typedef struct {
    char *line; /* exactly as the portal wrote it */
    Kind kind;
    char *key;  /* window identifier or output name */
    char *title, *subtitle;
    GIcon *icon;
    cairo_surface_t *thumb;
    GtkWidget *tile, *child;
} Choice;

static GPtrArray *choices;
static GtkWidget *window, *share_button, *stack;
static Thumbs *thumbs;
static int status = 1;
static const char *prompt;

static GOptionEntry entries[] = {
    {"prompt", 'p', 0, G_OPTION_ARG_STRING, &prompt, "Ignored, for dmenu compatibility", "TEXT"},
    {NULL, 0, 0, 0, NULL, NULL, NULL},
};

static const char css_light[] =
    "@define-color sp_bg #f5f5f7; @define-color sp_tile #e3e3e8; @define-color sp_ink #1d1d1f;"
    "@define-color sp_muted #6e6e73; @define-color sp_button #e5e5ea;"
    "@define-color sp_button_hover #dcdce1; @define-color sp_line rgba(0,0,0,0.08);";
static const char css_dark[] =
    "@define-color sp_bg #1e1e20; @define-color sp_tile #2c2c2e; @define-color sp_ink #f2f2f7;"
    "@define-color sp_muted #a1a1a6; @define-color sp_button #3a3a3c;"
    "@define-color sp_button_hover #444446; @define-color sp_line rgba(255,255,255,0.08);";
static const char css[] =
    ".share-picker { background-color: @sp_bg; color: @sp_ink; font-family: Inter, 'Inter Variable', sans-serif; }"
    /* As a floating panel the window itself is clear and the card carries the colour, corners and shadow. */
    "window.share-picker.sp-floating { background-color: transparent; }"
    ".sp-floating .sp-card { background-color: @sp_bg; border-radius: 16px; margin: 30px;"
    "  box-shadow: 0 16px 44px rgba(0,0,0,0.34), 0 0 0 1px @sp_line; }"
    ".share-picker label { color: @sp_ink; }"
    ".share-picker .sp-title { font-size: 17px; font-weight: 700; }"
    ".share-picker .sp-lead { color: @sp_muted; font-size: 13px; }"
    ".share-picker .sp-muted { color: @sp_muted; font-size: 11.5px; }"
    ".share-picker .sp-name { font-size: 12.5px; font-weight: 500; }"
    ".share-picker scrolledwindow, .share-picker flowbox, .share-picker viewport { background: transparent; border: none; }"
    ".share-picker flowboxchild { padding: 6px; border-radius: 14px; background: transparent; outline: none; }"
    ".share-picker flowboxchild:selected { background: transparent; }"
    ".share-picker .sp-tile { background-color: @sp_tile; border-radius: 12px; border: 3px solid transparent; padding: 5px; }"
    ".share-picker flowboxchild:hover .sp-tile { border-color: alpha(@sp_accent, 0.35); }"
    ".share-picker flowboxchild:selected .sp-tile { border-color: @sp_accent; }"
    ".share-picker flowboxchild:selected .sp-name { color: @sp_accent; }"
    ".share-picker .sp-segments { background-color: @sp_button; border-radius: 9px; padding: 2px; }"
    ".share-picker .sp-segments button { background: transparent; border: none; box-shadow: none; text-shadow: none;"
    "  border-radius: 7px; min-height: 24px; padding: 0 18px; color: @sp_ink; font-weight: 500; }"
    ".share-picker .sp-segments button:checked { background-color: @sp_bg; box-shadow: 0 1px 3px rgba(0,0,0,0.18); }"
    ".share-picker .sp-button { background-image: none; background-color: @sp_button; color: @sp_ink; border: none;"
    "  box-shadow: none; text-shadow: none; border-radius: 8px; min-height: 30px; padding: 0 20px; font-weight: 500; }"
    ".share-picker .sp-button:hover { background-color: @sp_button_hover; }"
    ".share-picker .sp-button.sp-share { background-color: @sp_accent; color: @sp_on_accent; font-weight: 600; }"
    ".share-picker .sp-button.sp-share label { color: @sp_on_accent; }"
    ".share-picker .sp-button.sp-share:hover { background-color: shade(@sp_accent, 1.08); }"
    ".share-picker .sp-button.sp-share:disabled { background-color: alpha(@sp_accent, 0.4); }"
    ".share-picker .sp-empty { color: @sp_muted; font-size: 13px; }"
    ".share-picker .sp-rule { background-color: @sp_line; min-height: 1px; }";

static gboolean prefers_dark(void) {
    GtkSettings *s = gtk_settings_get_default();
    gboolean dark = FALSE;
    char *theme = NULL;
    g_object_get(s, "gtk-application-prefer-dark-theme", &dark, "gtk-theme-name", &theme, NULL);
    const char *forced = g_getenv("GTK_THEME"); /* "Stillo-Light", "Adwaita:dark" */
    if (forced && *forced) {
        g_free(theme);
        theme = g_strdup(forced);
        dark = FALSE;
    }
    char *lower = theme ? g_ascii_strdown(theme, -1) : NULL;
    if (lower && strstr(lower, "dark")) dark = TRUE;
    g_free(lower);
    g_free(theme);
    return dark;
}

static void load_css(void) {
    gboolean dark = prefers_dark();
    g_autofree char *theme = NULL;
    g_object_get(gtk_settings_get_default(), "gtk-theme-name", &theme, NULL);
    const FgPalette *colors = fg_palette_of_theme(theme);
    g_autofree char *accent = g_strdup_printf("@define-color sp_accent %s; @define-color sp_on_accent %s;",
        fg_palette_color(colors, dark, FG_TONE_ACCENT), fg_palette_color(colors, dark, FG_TONE_ON_ACCENT));
    char *all = g_strconcat(dark ? css_dark : css_light, accent, css, NULL);
    GtkCssProvider *p = gtk_css_provider_new();
    gtk_css_provider_load_from_data(p, all, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(p),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);
    g_free(all);
}

/* ---- choices ---- */

static GDesktopAppInfo *app_for(const char *app_id) {
    if (!app_id || !*app_id) return NULL;
    char *id = g_strconcat(app_id, ".desktop", NULL);
    GDesktopAppInfo *info = g_desktop_app_info_new(id);
    g_free(id);
    if (!info) {
        char *lower = g_ascii_strdown(app_id, -1);
        id = g_strconcat(lower, ".desktop", NULL);
        info = g_desktop_app_info_new(id);
        g_free(id);
        g_free(lower);
    }
    if (!info) {
        char ***found = g_desktop_app_info_search(app_id);
        if (found && found[0] && found[0][0]) info = g_desktop_app_info_new(found[0][0]);
        for (int i = 0; found && found[i]; ++i) g_strfreev(found[i]);
        g_free(found);
    }
    return info;
}

static Choice *parse(const char *line) {
    Choice *c = g_new0(Choice, 1);
    c->line = g_strdup(line);
    c->kind = KIND_OTHER;
    /* xdg-desktop-portal-wlr before 0.8 offers bare connector names ("DP-1"). */
    gboolean bare_output = !strchr(line, ' ') && thumbs_output_info(thumbs, line, NULL, NULL, NULL, NULL);
    if (g_str_has_prefix(line, "Monitor: ") || bare_output) {
        const char *rest = bare_output ? line : line + strlen("Monitor: ");
        const char *space = strchr(rest, ' ');
        c->kind = KIND_SCREEN;
        c->key = space ? g_strndup(rest, (gsize)(space - rest)) : g_strdup(rest);
        const char *description = space ? space + 1 : NULL;
        int w = 0, h = 0;
        const char *live = NULL, *model = NULL;
        if (thumbs_output_info(thumbs, c->key, &model, &live, &w, &h) && live && *live) description = live;
        /* The model reads best ("U28E590"); wlroots' description is "Make Model Serial (NAME)". */
        char *suffix = g_strdup_printf(" (%s)", c->key);
        char *title = g_strdup(model ? model : description && *description ? description : c->key);
        if (g_str_has_suffix(title, suffix)) title[strlen(title) - strlen(suffix)] = '\0';
        c->title = title;
        c->subtitle = w > 0 ? g_strdup_printf("%s \u00b7 %d \u00d7 %d", c->key, w, h) : g_strdup(c->key);
        g_free(suffix);
        c->icon = g_themed_icon_new("video-display");
    } else if (g_str_has_prefix(line, "Window: ") && g_str_has_suffix(line, ")")) {
        const char *rest = line + strlen("Window: ");
        const char *open = g_strrstr(rest, " (");
        if (open) {
            c->kind = KIND_WINDOW;
            c->key = g_strndup(open + 2, strlen(open + 2) - 1);
            const char *app_id = NULL, *title = NULL;
            thumbs_toplevel_info(thumbs, c->key, &app_id, &title);
            c->title = title && *title ? g_strdup(title) : g_strndup(rest, (gsize)(open - rest));
            GDesktopAppInfo *app = app_for(app_id);
            if (app) {
                c->subtitle = g_strdup(g_app_info_get_display_name(G_APP_INFO(app)));
                GIcon *icon = g_app_info_get_icon(G_APP_INFO(app));
                if (icon) c->icon = g_object_ref(icon);
                g_object_unref(app);
            } else if (app_id && *app_id) {
                c->subtitle = g_strdup(app_id);
            }
            if (!c->icon && app_id && *app_id) c->icon = g_themed_icon_new_with_default_fallbacks(app_id);
            if (!c->icon) c->icon = g_themed_icon_new("application-x-executable");
            if (!*c->title) {
                g_free(c->title);
                c->title = g_strdup(c->subtitle ? c->subtitle : "Window");
            }
        }
    }
    if (c->kind == KIND_OTHER) {
        c->title = g_strdup(line);
        c->icon = g_themed_icon_new("application-x-executable");
    }
    return c;
}

/* ---- tiles ---- */

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static void paint_icon(GtkWidget *widget, cairo_t *cr, GIcon *gicon, int size, double cx, double cy) {
    if (!gicon) return;
    int scale = gtk_widget_get_scale_factor(widget);
    GtkIconInfo *info = gtk_icon_theme_lookup_by_gicon_for_scale(gtk_icon_theme_get_default(), gicon, size, scale,
                                                                 GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!info) info = gtk_icon_theme_lookup_icon_for_scale(gtk_icon_theme_get_default(), "application-x-executable",
                                                           size, scale, GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!info) return;
    GdkPixbuf *pixbuf = gtk_icon_info_load_icon(info, NULL);
    if (pixbuf) {
        cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf(pixbuf, scale, NULL);
        cairo_set_source_surface(cr, s, cx - size / 2.0, cy - size / 2.0);
        cairo_paint(cr);
        cairo_surface_destroy(s);
        g_object_unref(pixbuf);
    }
    g_object_unref(info);
}

static gboolean draw_tile(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Choice *c = data;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    if (c->thumb) {
        double tw = cairo_image_surface_get_width(c->thumb), th = cairo_image_surface_get_height(c->thumb);
        double scale = MIN(w / tw, h / th);
        double dw = tw * scale, dh = th * scale, x = (w - dw) / 2, y = (h - dh) / 2;
        cairo_save(cr);
        rounded(cr, x, y, dw, dh, c->kind == KIND_SCREEN ? 6 : 4);
        cairo_clip(cr);
        cairo_translate(cr, x, y);
        cairo_scale(cr, scale, scale);
        cairo_set_source_surface(cr, c->thumb, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        cairo_restore(cr);
        /* A window's app icon sits on its picture's corner, as in the overview. */
        if (c->kind == KIND_WINDOW) paint_icon(widget, cr, c->icon, 32, w - 22, h - 20);
    } else {
        paint_icon(widget, cr, c->icon, 56, w / 2, h / 2);
    }
    return FALSE;
}

static void got_thumb(cairo_surface_t *img, gpointer data) {
    Choice *c = data;
    if (!img) return;
    c->thumb = cairo_surface_reference(img);
    if (c->tile) gtk_widget_queue_draw(c->tile);
}

static GtkWidget *label(const char *text, const char *style, gboolean wrap) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), wrap ? 0 : 0.5f);
    if (wrap) {
        gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(l), 70);
    } else {
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(l), 26);
    }
    if (style) gtk_style_context_add_class(gtk_widget_get_style_context(l), style);
    return l;
}

static GtkWidget *card(Choice *c) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(frame), "sp-tile");
    c->tile = gtk_drawing_area_new();
    gtk_widget_set_size_request(c->tile, TILE_W, TILE_H);
    g_signal_connect(c->tile, "draw", G_CALLBACK(draw_tile), c);
    gtk_container_add(GTK_CONTAINER(frame), c->tile);
    gtk_container_add(GTK_CONTAINER(box), frame);
    GtkWidget *name = label(c->title, "sp-name", FALSE);
    gtk_widget_set_margin_top(name, 2);
    gtk_container_add(GTK_CONTAINER(box), name);
    if (c->subtitle) gtk_container_add(GTK_CONTAINER(box), label(c->subtitle, "sp-muted", FALSE));
    c->child = gtk_flow_box_child_new();
    gtk_container_add(GTK_CONTAINER(c->child), box);
    g_object_set_data(G_OBJECT(c->child), "choice", c);
    char *accessible = c->subtitle ? g_strdup_printf("%s, %s", c->title, c->subtitle) : g_strdup(c->title);
    atk_object_set_name(gtk_widget_get_accessible(c->child), accessible);
    g_free(accessible);
    return c->child;
}

/* ---- the window ---- */

static Choice *selected(void) {
    GtkWidget *visible = gtk_stack_get_visible_child(GTK_STACK(stack));
    GtkWidget *flow = visible ? g_object_get_data(G_OBJECT(visible), "flow") : NULL;
    if (!flow) return NULL;
    GList *sel = gtk_flow_box_get_selected_children(GTK_FLOW_BOX(flow));
    Choice *c = sel ? g_object_get_data(G_OBJECT(sel->data), "choice") : NULL;
    g_list_free(sel);
    return c;
}

static void update_share(void) {
    gtk_widget_set_sensitive(share_button, selected() != NULL);
}

static void share(void) {
    Choice *c = selected();
    if (!c) return;
    printf("%s\n", c->line);
    fflush(stdout);
    status = 0;
    gtk_widget_destroy(window);
}

static void share_clicked(GtkButton *b, gpointer data) { (void)b; (void)data; share(); }
static void cancel_clicked(GtkButton *b, gpointer data) { (void)b; (void)data; gtk_widget_destroy(window); }
static void activated(GtkFlowBox *f, GtkFlowBoxChild *child, gpointer data) {
    (void)f; (void)child; (void)data;
    share();
}
static void selection_changed(GtkFlowBox *f, gpointer data) { (void)f; (void)data; update_share(); }

static gboolean key_pressed(GtkWidget *w, GdkEventKey *e, gpointer data) {
    (void)w; (void)data;
    if (e->keyval == GDK_KEY_Escape) {
        gtk_widget_destroy(window);
        return TRUE;
    }
    if (e->keyval == GDK_KEY_Return || e->keyval == GDK_KEY_KP_Enter) {
        share();
        return TRUE;
    }
    return FALSE;
}

static void segment_toggled(GtkToggleButton *button, gpointer data) {
    if (!gtk_toggle_button_get_active(button)) return;
    gtk_stack_set_visible_child_name(GTK_STACK(stack), data);
    GtkWidget *page = gtk_stack_get_visible_child(GTK_STACK(stack));
    GtkWidget *flow = g_object_get_data(G_OBJECT(page), "flow");
    GList *sel = flow ? gtk_flow_box_get_selected_children(GTK_FLOW_BOX(flow)) : NULL;
    if (sel) gtk_widget_grab_focus(sel->data);
    g_list_free(sel);
    update_share();
}

static GtkWidget *page(Kind kind) {
    GtkWidget *flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_BROWSE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(flow), FALSE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 2);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 3);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 8);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 8);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    atk_object_set_name(gtk_widget_get_accessible(flow), kind == KIND_SCREEN ? "Screens" : "Windows");
    GtkFlowBoxChild *first = NULL;
    for (guint i = 0; i < choices->len; ++i) {
        Choice *c = choices->pdata[i];
        if ((kind == KIND_SCREEN) != (c->kind == KIND_SCREEN)) continue;
        GtkWidget *child = card(c);
        gtk_container_add(GTK_CONTAINER(flow), child);
        if (!first) first = GTK_FLOW_BOX_CHILD(child);
        if (c->kind == KIND_WINDOW) thumbs_capture_toplevel(thumbs, c->key, TILE_W * 2, TILE_H * 2, got_thumb, c);
        else if (c->kind == KIND_SCREEN) thumbs_capture_output(thumbs, c->key, TILE_W * 2, TILE_H * 2, got_thumb, c);
    }
    if (first) gtk_flow_box_select_child(GTK_FLOW_BOX(flow), first);
    g_signal_connect(flow, "child-activated", G_CALLBACK(activated), NULL);
    g_signal_connect(flow, "selected-children-changed", G_CALLBACK(selection_changed), NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 2 * (TILE_H + 90));
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), TILE_H + 70);
    gtk_container_add(GTK_CONTAINER(scroll), flow);
    g_object_set_data(G_OBJECT(scroll), "flow", flow);
    return scroll;
}

static GtkWidget *empty_page(const char *text) {
    GtkWidget *l = label(text, "sp-empty", TRUE);
    gtk_label_set_xalign(GTK_LABEL(l), 0.5f);
    gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
    gtk_widget_set_size_request(l, -1, TILE_H + 70);
    return l;
}

static void quit(GtkWidget *w, gpointer data) { (void)w; (void)data; gtk_main_quit(); }

int main(int argc, char **argv) {
    GError *error = NULL;
    if (!gtk_init_with_args(&argc, &argv, "- choose a window or screen to share", entries, NULL, &error)) {
        fprintf(stderr, "stillo-share-picker: %s\n", error ? error->message : "cannot open the display");
        g_clear_error(&error);
        return 2;
    }
    g_set_prgname("stillo-share-picker");
    thumbs = thumbs_new();
    choices = g_ptr_array_new();
    char line[4096];
    int windows = 0, screens = 0;
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = '\0';
        if (!*line) continue;
        Choice *c = parse(line);
        if (c->kind == KIND_SCREEN) screens++;
        else windows++;
        g_ptr_array_add(choices, c);
    }
    /* The portal only lists windows when the app asked for windows; an empty list still deserves an answer. */
    gboolean want_windows = windows > 0 || screens == 0;
    gboolean want_screens = screens > 0;
    load_css();

    window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "Share Screen");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window), FALSE);
    gtk_window_set_keep_above(GTK_WINDOW(window), TRUE);
    gtk_window_set_position(GTK_WINDOW(window), GTK_WIN_POS_CENTER);
    gtk_window_set_icon_name(GTK_WINDOW(window), "video-display");
    gtk_style_context_add_class(gtk_widget_get_style_context(window), "share-picker");
    /* On Wayland the picker floats centred above everything, like a system sheet: it is not a window
     * that could itself be shared, shuffled behind others or listed in the dock. */
    gboolean floating = FALSE;
#ifdef GDK_WINDOWING_WAYLAND
    floating = GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()) && gtk_layer_is_supported();
#endif
    if (floating) {
        GdkVisual *rgba = gdk_screen_get_rgba_visual(gtk_widget_get_screen(window));
        if (rgba) gtk_widget_set_visual(window, rgba);
        gtk_widget_set_app_paintable(window, TRUE);
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-share-picker");
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        gtk_style_context_add_class(gtk_widget_get_style_context(window), "sp-floating");
    }
    g_signal_connect(window, "destroy", G_CALLBACK(quit), NULL);
    g_signal_connect(window, "key-press-event", G_CALLBACK(key_pressed), NULL);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(outer), "sp-card");
    gtk_container_add(GTK_CONTAINER(window), outer);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    g_object_set(body, "margin-start", 24, "margin-end", 24, "margin-top", 22, "margin-bottom", 14, NULL);
    gtk_container_add(GTK_CONTAINER(outer), body);

    const char *heading = want_windows && want_screens ? "Choose what to share"
                        : want_screens ? (screens > 1 ? "Choose a screen to share" : "Share your screen")
                        : "Choose a window to share";
    GtkWidget *title = label(heading, "sp-title", TRUE);
    gtk_container_add(GTK_CONTAINER(body), title);
    GtkWidget *lead = label(want_windows && want_screens
                                ? "The app will see everything in the window or screen you choose, until you stop sharing."
                                : want_screens ? "The app will see everything on the screen you choose, until you stop sharing."
                                               : "The app will see only the window you choose, until you stop sharing.",
                            "sp-lead", TRUE);
    gtk_container_add(GTK_CONTAINER(body), lead);

    stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_vhomogeneous(GTK_STACK(stack), FALSE);
    gtk_stack_set_interpolate_size(GTK_STACK(stack), TRUE);
    if (want_windows)
        gtk_stack_add_named(GTK_STACK(stack), windows ? page(KIND_WINDOW) : empty_page("There are no open windows to share."),
                            "windows");
    if (want_screens) gtk_stack_add_named(GTK_STACK(stack), page(KIND_SCREEN), "screens");

    if (want_windows && want_screens) {
        GtkWidget *segments = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(segments), "sp-segments");
        gtk_widget_set_halign(segments, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_top(segments, 12);
        GtkWidget *win = gtk_radio_button_new_with_label(NULL, "Windows");
        GtkWidget *scr = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(win), "Screens");
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(win), FALSE);
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(scr), FALSE);
        gtk_container_add(GTK_CONTAINER(segments), win);
        gtk_container_add(GTK_CONTAINER(segments), scr);
        g_signal_connect(win, "toggled", G_CALLBACK(segment_toggled), "windows");
        g_signal_connect(scr, "toggled", G_CALLBACK(segment_toggled), "screens");
        gtk_container_add(GTK_CONTAINER(body), segments);
    }
    gtk_widget_set_margin_top(stack, 14);
    gtk_container_add(GTK_CONTAINER(body), stack);

    GtkWidget *rule = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(rule), "sp-rule");
    gtk_container_add(GTK_CONTAINER(outer), rule);
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    g_object_set(footer, "margin-start", 24, "margin-end", 24, "margin-top", 14, "margin-bottom", 16, NULL);
    gtk_container_add(GTK_CONTAINER(outer), footer);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    share_button = gtk_button_new_with_label("Share");
    gtk_style_context_add_class(gtk_widget_get_style_context(cancel), "sp-button");
    gtk_style_context_add_class(gtk_widget_get_style_context(share_button), "sp-button");
    gtk_style_context_add_class(gtk_widget_get_style_context(share_button), "sp-share");
    gtk_box_pack_end(GTK_BOX(footer), share_button, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(footer), cancel, FALSE, FALSE, 0);
    g_signal_connect(cancel, "clicked", G_CALLBACK(cancel_clicked), NULL);
    g_signal_connect(share_button, "clicked", G_CALLBACK(share_clicked), NULL);

    gtk_widget_set_size_request(outer, 3 * (TILE_W + 30) + 48, -1);
    gtk_widget_show_all(window);
    if (want_windows) gtk_stack_set_visible_child_name(GTK_STACK(stack), "windows");
    update_share();
    gtk_widget_grab_focus(share_button);
    gtk_main();
    thumbs_free(thumbs);
    return status;
}
