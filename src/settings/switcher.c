#include "settings.h"
#include <math.h>

/* Settings > Multitasking > Window Switcher: what Alt+Tab lists and how it looks. Both window managers read
 * org.stillo.desktop.switcher each time the switcher opens (src/core/switcher.c), so changes apply at once.
 * A small drawing at the top shows the switcher as the choices below make it. */

#define SWITCHER_SCHEMA "org.stillo.desktop.switcher"

typedef struct {
    GSettings *settings;
    GtkWidget *art, *profiles;
    GPtrArray *segments; /* toggle buttons, each with its key and nick */
    gboolean updating;
} Section;

static void section_free(gpointer data) {
    Section *s = data;
    g_signal_handlers_disconnect_by_data(s->settings, s);
    g_object_unref(s->settings);
    g_ptr_array_unref(s->segments);
    g_free(s);
}

static GdkRGBA accent(GtkWidget *widget) {
    GdkRGBA color = {0.04, 0.52, 1.0, 1};
    gtk_style_context_lookup_color(gtk_widget_get_style_context(widget), "theme_selected_bg_color", &color);
    return color;
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
}

/* App colours for the drawing's windows and icons. */
static const double tints[][3] = {{.04, .52, 1.}, {.20, .78, .35}, {1., .58, 0.}, {.69, .32, .87}, {1., .23, .19}};

static gboolean draw_art(GtkWidget *widget, cairo_t *cr, Section *s) {
    double aw = gtk_widget_get_allocated_width(widget), ah = gtk_widget_get_allocated_height(widget);
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA fg;
    gtk_style_context_get_color(style, GTK_STATE_FLAG_NORMAL, &fg);
    gboolean dark = (fg.red + fg.green + fg.blue) / 3 > .5;
    /* A desktop in miniature. */
    double dw = MIN(aw - 8, (ah - 8) * 16. / 9.), dh = dw * 9. / 16.;
    double dx = floor((aw - dw) / 2), dy = floor((ah - dh) / 2);
    cairo_save(cr);
    rounded(cr, dx, dy, dw, dh, 10);
    cairo_clip(cr);
    cairo_pattern_t *sky = cairo_pattern_create_linear(dx, dy, dx + dw, dy + dh);
    cairo_pattern_add_color_stop_rgb(sky, 0, dark ? .16 : .62, dark ? .22 : .74, dark ? .36 : .92);
    cairo_pattern_add_color_stop_rgb(sky, 1, dark ? .30 : .86, dark ? .18 : .70, dark ? .32 : .86);
    cairo_set_source(cr, sky);
    cairo_paint(cr);
    cairo_pattern_destroy(sky);
    g_autofree char *group = g_settings_get_string(s->settings, "group");
    g_autofree char *look = g_settings_get_string(s->settings, "style");
    g_autofree char *size = g_settings_get_string(s->settings, "size");
    gboolean apps = g_str_equal(group, "apps"), icons = g_str_equal(look, "icons");
    double k = g_str_equal(size, "small") ? .8 : g_str_equal(size, "large") ? 1.2 : 1.;
    /* Windows grouped into apps: blue has three windows, green one, orange two. */
    int window_app[] = {0, 1, 0, 2, 0, 2};
    int count = apps ? 3 : 6;
    int counts[] = {3, 1, 2};
    double cell_h = (icons ? dh * .20 : dh * .19) * k, cell_w = icons ? cell_h : cell_h * 1.45;
    double pad = dh * .035, gap = dh * .03;
    double pw = count * cell_w + (count - 1) * gap + 2 * pad, ph = cell_h + 2 * pad + (icons ? dh * .07 : dh * .07);
    if (pw > dw * .94) {
        double shrink = dw * .94 / pw;
        cell_w *= shrink, cell_h *= shrink, pw = dw * .94, ph = cell_h + 2 * pad + dh * .07;
    }
    double px = dx + (dw - pw) / 2, py = dy + (dh - ph) / 2;
    rounded(cr, px, py + 3, pw, ph, 12);
    cairo_set_source_rgba(cr, 0, 0, 0, .18);
    cairo_fill(cr);
    rounded(cr, px, py, pw, ph, 12);
    cairo_set_source_rgba(cr, dark ? .16 : .97, dark ? .16 : .97, dark ? .17 : .98, .86);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .12);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    GdkRGBA ring = accent(widget);
    for (int i = 0; i < count; ++i) {
        int app = apps ? i : window_app[i];
        double x = px + pad + i * (cell_w + gap), y = py + pad;
        if (i == 1) {
            rounded(cr, x - 3, y - 3, cell_w + 6, cell_h + dh * .07 + 2, 7);
            cairo_set_source_rgba(cr, ring.red, ring.green, ring.blue, 1);
            cairo_set_line_width(cr, 1.6);
            cairo_stroke(cr);
        }
        const double *t = tints[app];
        if (icons) {
            rounded(cr, x + cell_w * .1, y + cell_h * .1, cell_w * .8, cell_h * .8, cell_w * .2);
            cairo_set_source_rgb(cr, t[0], t[1], t[2]);
            cairo_fill(cr);
        } else {
            if (apps && counts[i] > 1) {
                rounded(cr, x + cell_w * .12, y - 3, cell_w * .76, cell_h, 4);
                cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .14);
                cairo_fill(cr);
            }
            rounded(cr, x, y, cell_w, cell_h, 4);
            cairo_set_source_rgb(cr, dark ? .24 : .99, dark ? .24 : .99, dark ? .26 : 1);
            cairo_fill(cr);
            cairo_rectangle(cr, x, y + 3, cell_w, cell_h * .16);
            cairo_set_source_rgba(cr, t[0], t[1], t[2], .85);
            cairo_fill(cr);
            for (int line = 0; line < 3; ++line) {
                cairo_rectangle(cr, x + cell_w * .12, y + cell_h * (.36 + line * .17), cell_w * (line == 2 ? .45 : .76),
                                cell_h * .07);
                cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .16);
                cairo_fill(cr);
            }
        }
        /* The caption: a dot of the app's colour and a line of text. */
        double cy = y + cell_h + dh * .035;
        if (!icons || i == 1) {
            cairo_arc(cr, x + cell_w * .5 - cell_w * .22, cy, dh * .012, 0, 2 * G_PI);
            cairo_set_source_rgb(cr, t[0], t[1], t[2]);
            cairo_fill(cr);
            cairo_rectangle(cr, x + cell_w * .5 - cell_w * .14, cy - dh * .006, cell_w * .4, dh * .012);
            cairo_set_source_rgba(cr, dark ? 1 : 0, dark ? 1 : 0, dark ? 1 : 0, .45);
            cairo_fill(cr);
        }
    }
    cairo_restore(cr);
    rounded(cr, dx + .5, dy + .5, dw - 1, dh - 1, 9.5);
    cairo_set_source_rgba(cr, 0, 0, 0, .18);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return TRUE;
}

static void sync(Section *s) {
    s->updating = TRUE;
    for (guint i = 0; i < s->segments->len; ++i) {
        GtkWidget *b = s->segments->pdata[i];
        g_autofree char *value = g_settings_get_string(s->settings, g_object_get_data(G_OBJECT(b), "key"));
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), g_str_equal(value, g_object_get_data(G_OBJECT(b), "nick")));
    }
    g_autofree char *group = g_settings_get_string(s->settings, "group");
    if (s->profiles) gtk_widget_set_sensitive(s->profiles, g_str_equal(group, "apps"));
    s->updating = FALSE;
    gtk_widget_queue_draw(s->art);
}

static void changed(GSettings *settings, const char *key, Section *s) {
    (void)settings;
    (void)key;
    sync(s);
}

static void segment_toggled(GtkToggleButton *button, Section *s) {
    if (s->updating || !gtk_toggle_button_get_active(button)) return;
    g_settings_set_string(s->settings, g_object_get_data(G_OBJECT(button), "key"),
                          g_object_get_data(G_OBJECT(button), "nick"));
}

/* Linked buttons that choose one value of an enum key, as macOS's segmented controls. */
static GtkWidget *segments(Section *s, const char *key, const char *name, const char *const *nicks,
                           const char *const *labels) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "linked");
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-segmented");
    GSList *group = NULL;
    for (int i = 0; nicks[i]; ++i) {
        GtkWidget *b = gtk_radio_button_new_with_label(group, labels[i]);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        g_object_set_data(G_OBJECT(b), "key", (gpointer)key);
        g_object_set_data(G_OBJECT(b), "nick", (gpointer)nicks[i]);
        g_autofree char *accessible = g_strdup_printf("%s: %s", name, labels[i]);
        atk_object_set_name(gtk_widget_get_accessible(b), accessible);
        g_signal_connect(b, "toggled", G_CALLBACK(segment_toggled), s);
        gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
        g_ptr_array_add(s->segments, b);
    }
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    return box;
}

static GtkWidget *choice(GSettings *settings, const char *key, const char *name, const char *const *nicks,
                         const char *const *labels) {
    GtkWidget *combo = gtk_combo_box_text_new();
    for (int i = 0; nicks[i]; ++i) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), nicks[i], labels[i]);
    g_settings_bind(settings, key, combo, "active-id", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(combo), name);
    gtk_widget_set_valign(combo, GTK_ALIGN_CENTER);
    return combo;
}

static GtkWidget *toggle(GSettings *settings, const char *key, const char *name) {
    GtkWidget *sw = gtk_switch_new();
    g_settings_bind(settings, key, sw, "active", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(sw), name);
    gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
    return sw;
}

static char *delay_text(GtkScale *scale, double value, gpointer data) {
    (void)scale;
    (void)data;
    return value < 1 ? g_strdup("At once") : g_strdup_printf("%.0f ms", value);
}

static void open_keyboard(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    fg_show_page(KEYBOARD);
}

/* The shortcut as people read it: "<Alt>grave" becomes "Alt+`". */
static char *shortcut_text(const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.stillo.desktop.keybindings", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, key)) return NULL;
    g_autoptr(GSettings) keys = g_settings_new_full(schema, NULL, NULL);
    g_auto(GStrv) accels = g_settings_get_strv(keys, key);
    if (!accels[0]) return g_strdup("Off");
    guint sym;
    GdkModifierType mods;
    gtk_accelerator_parse(accels[0], &sym, &mods);
    return sym ? gtk_accelerator_get_label(sym, mods) : g_strdup(accels[0]);
}

void fg_switcher_section(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Window Switcher");
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, SWITCHER_SCHEMA, TRUE) : NULL;
    if (!schema) {
        fg_row(card, "Window switcher preferences unavailable", "Reinstall Stillo to restore its settings schemas.", NULL);
        return;
    }
    Section *s = g_new0(Section, 1);
    s->settings = g_settings_new_full(schema, NULL, NULL);
    s->segments = g_ptr_array_new();
    g_object_set_data_full(G_OBJECT(card), "fg-switcher", s, section_free);
    g_signal_connect(s->settings, "changed", G_CALLBACK(changed), s);

    s->art = gtk_drawing_area_new();
    gtk_widget_set_size_request(s->art, 360, 170);
    gtk_widget_set_margin_top(s->art, 14);
    gtk_widget_set_margin_bottom(s->art, 8);
    g_signal_connect(s->art, "draw", G_CALLBACK(draw_art), s);
    g_object_set_data_full(G_OBJECT(s->art), "fg-title", g_strdup("Window switcher preview"), g_free);
    atk_object_set_name(gtk_widget_get_accessible(s->art), "Window switcher preview");
    fg_card_add(card, s->art);

    static const char *const group_nicks[] = {"windows", "apps", NULL};
    static const char *const group_labels[] = {"Every Window", "Apps", NULL};
    fg_row(card, "Show", "Apps lists each app once; Alt+` or Down shows its windows.",
           segments(s, "group", "Show", group_nicks, group_labels));
    static const char *const style_nicks[] = {"previews", "icons", NULL};
    static const char *const style_labels[] = {"Live Previews", "Icons", NULL};
    fg_row(card, "Look", NULL, segments(s, "style", "Look", style_nicks, style_labels));
    static const char *const size_nicks[] = {"small", "medium", "large", NULL};
    static const char *const size_labels[] = {"Small", "Medium", "Large", NULL};
    fg_row(card, "Size", "Previews shrink further when many windows are open.",
           segments(s, "size", "Size", size_nicks, size_labels));
    GtkWidget *apart = toggle(s->settings, "separate-profiles", "Keep app profiles apart");
    fg_row(card, "Keep app profiles apart",
           "With apps grouped, each profile of an app (another account, say) gets its own place, labelled with its name.",
           apart);
    s->profiles = gtk_widget_get_parent(apart);

    card = fg_group(body, "Windows in the Switcher");
    static const char *const ws_nicks[] = {"current", "all", NULL};
    static const char *const ws_labels[] = {"Current Workspace", "All Workspaces", NULL};
    fg_row(card, "Windows from", "Choosing a window on another workspace goes to that workspace.",
           choice(s->settings, "workspaces", "Windows from", ws_nicks, ws_labels));
    static const char *const display_nicks[] = {"all", "current", NULL};
    static const char *const display_labels[] = {"All Displays", "Display with the Pointer", NULL};
    fg_row(card, "Displays", "The switcher opens on the display with the pointer.",
           choice(s->settings, "displays", "Displays", display_nicks, display_labels));
    static const char *const order_nicks[] = {"recent", "opened", "name", NULL};
    static const char *const order_labels[] = {"Most Recently Used", "Order Opened", "App Name", NULL};
    fg_row(card, "Order", "Most recently used puts the previous window first, so a quick Alt+Tab goes back to it.",
           choice(s->settings, "order", "Order", order_nicks, order_labels));
    fg_row(card, "Include minimized windows", "They come last; choosing one restores it.",
           toggle(s->settings, "show-minimized", "Include minimized windows"));
    GtkWidget *delay = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 500, 10);
    gtk_scale_set_value_pos(GTK_SCALE(delay), GTK_POS_RIGHT);
    gtk_widget_set_size_request(delay, 240, -1);
    g_signal_connect(delay, "format-value", G_CALLBACK(delay_text), NULL);
    g_settings_bind(s->settings, "delay", gtk_range_get_adjustment(GTK_RANGE(delay)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(delay), "Show the switcher after");
    fg_row(card, "Show the switcher after", "A quicker press switches straight to the previous window.", delay);

    g_autofree char *forward = shortcut_text("switch-windows");
    g_autofree char *same = shortcut_text("switch-group");
    g_autofree char *keys = g_strdup_printf("%s for every window or app, %s for the windows of one app. Add Shift to go back.",
                                            forward ? forward : "Alt+Tab", same ? same : "Alt+`");
    GtkWidget *button = gtk_button_new_with_label("Keyboard Shortcuts…");
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    g_signal_connect(button, "clicked", G_CALLBACK(open_keyboard), NULL);
    fg_row(card, "Shortcuts", keys, button);
    sync(s);
}
