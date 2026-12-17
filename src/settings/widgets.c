#include "settings.h"
#include "background.h"
#include <string.h>

/* Settings > Widgets: plugin widgets on the desktop. The page turns them on, picks the corner they line up
 * from (a small picture of the desktop doubles as the picker), resets what was dragged by hand, and has a
 * page per plugin with its placement (top bar, desktop or both) and each widget's size. The shell reads
 * org.stillo.desktop.widgets; the widgets themselves come from the plugins over D-Bus. */

#define SCHEMA "org.stillo.desktop.widgets"
#define SERVICE "org.stillo.Plugins"
#define OBJECT "/org/stillo/Plugins"
#define API "org.stillo.Plugins1"

typedef struct {
    char *id, *name, *description, *icon, *runtime;
    gboolean enabled, running, top_bar;
} Source;

static GSettings *settings;
static GDBusConnection *bus;
static char *shown; /* the plugin whose page is open */

static void source_free(gpointer data) {
    Source *s = data;
    g_free(s->id); g_free(s->name); g_free(s->description); g_free(s->icon); g_free(s->runtime);
    g_free(s);
}

static GSettings *widget_settings(void) {
    if (settings) return settings;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, SCHEMA, TRUE) : NULL;
    if (schema) settings = g_settings_new_full(schema, NULL, NULL);
    return settings;
}

static void connect_bus(void);

static void host_changed(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)params; (void)data;
    if (fg_settings_page == WIDGETS) fg_refresh_later();
}

static void connect_bus(void) {
    if (bus) return;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus) g_dbus_connection_signal_subscribe(bus, SERVICE, API, "Changed", OBJECT, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                host_changed, NULL, NULL);
}

static gint by_name(gconstpointer a, gconstpointer b) {
    const Source *x = *(Source *const *)a, *y = *(Source *const *)b;
    return g_utf8_collate(x->name, y->name);
}

/* Installed plugins that offer desktop widgets, by name. */
static GPtrArray *read_sources(void) {
    connect_bus();
    g_autoptr(GVariant) reply = bus ? g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "List", NULL,
        G_VARIANT_TYPE("(a(sssbb))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL) : NULL;
    if (!reply) return NULL;
    GPtrArray *list = g_ptr_array_new_with_free_func(source_free);
    GVariantIter *iter;
    const char *id, *name, *description;
    gboolean enabled, running;
    g_variant_get(reply, "(a(sssbb))", &iter);
    while (g_variant_iter_next(iter, "(&s&s&sbb)", &id, &name, &description, &enabled, &running)) {
        g_autoptr(GVariant) info = g_dbus_connection_call_sync(bus, SERVICE, OBJECT, API, "Describe",
            g_variant_new("(s)", id), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, NULL, NULL);
        if (!info) continue;
        g_autoptr(GVariant) dict = g_variant_get_child_value(info, 0);
        g_autofree const char **provides = NULL;
        if (!g_variant_lookup(dict, "provides", "^a&s", &provides) || !g_strv_contains(provides, "desktop-widgets"))
            continue;
        Source *s = g_new0(Source, 1);
        s->id = g_strdup(id); s->name = g_strdup(name); s->description = g_strdup(description);
        s->enabled = enabled; s->running = running;
        s->top_bar = g_strv_contains(provides, "top-bar");
        const char *icon = "", *runtime = "";
        g_variant_lookup(dict, "icon", "&s", &icon);
        g_variant_lookup(dict, "runtime", "&s", &runtime);
        s->icon = g_strdup(*icon && gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), icon) ? icon
                                                                                                 : "stillo-widgets-symbolic");
        s->runtime = g_strdup(runtime);
        g_ptr_array_add(list, s);
    }
    g_variant_iter_free(iter);
    g_ptr_array_sort(list, by_name);
    return list;
}

/* ---- Placement: top bar, desktop or both ---- */

static char *placement_of(const char *plugin, gboolean top_bar) {
    if (!top_bar) return g_strdup("desktop");
    const char *chosen = NULL;
    g_autoptr(GVariant) map = g_settings_get_value(widget_settings(), "placement");
    if (g_variant_lookup(map, plugin, "&s", &chosen)) return g_strdup(chosen);
    return g_strdup("top-bar");
}

static void map_set(const char *key, const char *entry, const char *value) {
    g_autoptr(GVariant) old = g_settings_get_value(widget_settings(), key);
    GVariantBuilder map;
    g_variant_builder_init(&map, G_VARIANT_TYPE("a{ss}"));
    GVariantIter iter;
    const char *k, *v;
    g_variant_iter_init(&iter, old);
    while (g_variant_iter_next(&iter, "{&s&s}", &k, &v))
        if (!g_str_equal(k, entry)) g_variant_builder_add(&map, "{ss}", k, v);
    if (value) g_variant_builder_add(&map, "{ss}", entry, value);
    g_settings_set_value(widget_settings(), key, g_variant_builder_end(&map));
}

static void placement_toggled(GtkToggleButton *button, gpointer data) {
    if (!gtk_toggle_button_get_active(button)) return;
    map_set("placement", data, g_object_get_data(G_OBJECT(button), "placement"));
    /* Chosen for the desktop: bring back widgets that were removed from it. */
    if (!g_str_equal(g_object_get_data(G_OBJECT(button), "placement"), "top-bar")) {
        g_auto(GStrv) hidden = g_settings_get_strv(widget_settings(), "hidden");
        g_autofree char *prefix = g_strconcat((char *)data, "/", NULL);
        GStrvBuilder *kept = g_strv_builder_new();
        gboolean dropped = FALSE;
        for (guint n = 0; hidden[n]; n++) {
            if (g_str_has_prefix(hidden[n], prefix)) dropped = TRUE;
            else g_strv_builder_add(kept, hidden[n]);
        }
        g_auto(GStrv) list = g_strv_builder_end(kept);
        g_strv_builder_unref(kept);
        if (dropped) g_settings_set_strv(widget_settings(), "hidden", (const char *const *)list);
    }
    if (fg_settings_page == WIDGETS) fg_refresh_later();
}

GtkWidget *fg_widget_placement_control(const char *plugin) {
    static const char *const choices[][2] = {{"top-bar", "Top Bar"}, {"desktop", "Desktop"}, {"both", "Both"}};
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "linked");
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-segmented");
    if (!widget_settings()) return box;
    g_autofree char *current = placement_of(plugin, TRUE);
    GtkWidget *first = NULL;
    char *id = g_strdup(plugin);
    g_object_set_data_full(G_OBJECT(box), "plugin", id, g_free);
    for (guint i = 0; i < G_N_ELEMENTS(choices); i++) {
        GtkWidget *b = first ? gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(first), choices[i][1])
                             : gtk_radio_button_new_with_label(NULL, choices[i][1]);
        if (!first) first = b;
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        g_object_set_data(G_OBJECT(b), "placement", (gpointer)choices[i][0]);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), g_str_equal(current, choices[i][0]));
        g_signal_connect(b, "toggled", G_CALLBACK(placement_toggled), id);
        g_autofree char *spoken = g_strdup_printf("Show in %s", choices[i][1]);
        atk_object_set_name(gtk_widget_get_accessible(b), spoken);
        gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
    }
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    return box;
}

/* ---- The corner picker: a little desktop with the widgets in the chosen corner ---- */

static GdkPixbuf *thumbnail;
static char *thumbnail_for;

static GdkPixbuf *wallpaper(int width, int height) {
    g_autoptr(GSettings) background = fg_background_settings();
    g_autoptr(GSettings) interface = g_settings_new("org.gnome.desktop.interface");
    gboolean dark = fg_background_dark(interface);
    g_autofree char *choice = fg_background_choice(background, NULL, dark);
    g_autofree char *file = fg_background_file(choice, dark);
    g_autofree char *key = g_strdup_printf("%s %dx%d", file ? file : "", width, height);
    if (thumbnail && g_strcmp0(key, thumbnail_for) == 0) return thumbnail;
    g_clear_object(&thumbnail);
    g_free(thumbnail_for);
    thumbnail_for = g_strdup(key);
    if (file) {
        GdkPixbuf *picture = gdk_pixbuf_new_from_file_at_scale(file, width * 2, -1, TRUE, NULL);
        if (picture) {
            int pw = gdk_pixbuf_get_width(picture), ph = gdk_pixbuf_get_height(picture);
            double fill = MAX((double)width * 2 / pw, (double)height * 2 / ph);
            thumbnail = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width * 2, height * 2);
            gdk_pixbuf_scale(picture, thumbnail, 0, 0, width * 2, height * 2, (width * 2 - pw * fill) / 2,
                             (height * 2 - ph * fill) / 2, fill, fill, GDK_INTERP_BILINEAR);
            g_object_unref(picture);
        }
    }
    return thumbnail;
}

static void round_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

#define PREVIEW_W 248
#define PREVIEW_H 156

static int hover_corner = -1;

static int corner_at(double x, double y) {
    gboolean right = x > PREVIEW_W / 2.0, bottom = y > PREVIEW_H / 2.0;
    return right ? (bottom ? 2 : 0) : (bottom ? 3 : 1);
}

static void draw_widgets_at(cairo_t *cr, int corner, double alpha, gboolean on) {
    gboolean right = corner == 0 || corner == 2, bottom = corner == 2 || corner == 3;
    double unit = 18, gap = 4, edge = 8, top = 12 + 6, low = PREVIEW_H - 22;
    /* A medium widget and two small ones, as the desktop arranges them from that corner. */
    double band_x = right ? PREVIEW_W - edge - (2 * unit + gap) : edge;
    struct { double col, row, w; } shapes[] = {{0, 0, 2}, {0, 1, 1}, {1, 1, 1}};
    for (guint i = 0; i < G_N_ELEMENTS(shapes); i++) {
        double w = shapes[i].w * unit + (shapes[i].w - 1) * gap;
        double x = band_x + shapes[i].col * (unit + gap);
        double y = bottom ? low - (shapes[i].row + 1) * unit - shapes[i].row * gap : top + shapes[i].row * (unit + gap);
        round_rect(cr, x, y, w, unit, 4.5);
        cairo_set_source_rgba(cr, 1, 1, 1, (on ? 0.78 : 0.45) * alpha);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.10 * alpha);
        cairo_set_line_width(cr, 0.8);
        cairo_stroke(cr);
    }
}

static gboolean draw_preview(GtkWidget *area, cairo_t *cr, gpointer data) {
    (void)data;
    double w = PREVIEW_W, h = PREVIEW_H;
    cairo_save(cr);
    round_rect(cr, 0.5, 0.5, w - 1, h - 1, 10);
    cairo_clip(cr);
    GdkPixbuf *picture = wallpaper(PREVIEW_W, PREVIEW_H);
    if (picture) {
        cairo_save(cr);
        cairo_scale(cr, 0.5, 0.5);
        gdk_cairo_set_source_pixbuf(cr, picture, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
    } else {
        cairo_set_source_rgb(cr, 0.12, 0.16, 0.22);
        cairo_paint(cr);
    }
    /* The top bar and the dock, faintly. */
    cairo_set_source_rgba(cr, 0.1, 0.1, 0.11, 0.55);
    cairo_rectangle(cr, 0, 0, w, 10);
    cairo_fill(cr);
    round_rect(cr, w / 2 - 44, h - 14, 88, 10, 4);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.35);
    cairo_fill(cr);
    int corner = widget_settings() ? g_settings_get_enum(widget_settings(), "corner") : 0;
    gboolean on = widget_settings() && g_settings_get_boolean(widget_settings(), "show-widgets");
    if (hover_corner >= 0 && hover_corner != corner) draw_widgets_at(cr, hover_corner, 0.55, FALSE);
    draw_widgets_at(cr, corner, on ? 1 : 0.5, on);
    cairo_restore(cr);
    GtkStyleContext *style = gtk_widget_get_style_context(area);
    GdkRGBA line;
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &line);
    round_rect(cr, 0.5, 0.5, w - 1, h - 1, 10);
    cairo_set_source_rgba(cr, line.red, line.green, line.blue, 0.18);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    return TRUE;
}

static gboolean preview_motion(GtkWidget *area, GdkEventMotion *event, gpointer data) {
    (void)data;
    int corner = corner_at(event->x, event->y);
    if (corner != hover_corner) {
        hover_corner = corner;
        gtk_widget_queue_draw(area);
    }
    return FALSE;
}

static gboolean preview_leave(GtkWidget *area, GdkEventCrossing *event, gpointer data) {
    (void)event; (void)data;
    hover_corner = -1;
    gtk_widget_queue_draw(area);
    return FALSE;
}

static gboolean preview_press(GtkWidget *area, GdkEventButton *event, gpointer data) {
    (void)data;
    if (event->button != GDK_BUTTON_PRIMARY || !widget_settings()) return FALSE;
    g_settings_set_enum(widget_settings(), "corner", corner_at(event->x, event->y));
    gtk_widget_queue_draw(area);
    fg_refresh_later();
    return TRUE;
}

static GtkWidget *preview(void) {
    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_set_size_request(area, PREVIEW_W, PREVIEW_H);
    gtk_widget_set_halign(area, GTK_ALIGN_CENTER);
    gtk_widget_add_events(area, GDK_BUTTON_PRESS_MASK | GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(area, "draw", G_CALLBACK(draw_preview), NULL);
    g_signal_connect(area, "motion-notify-event", G_CALLBACK(preview_motion), NULL);
    g_signal_connect(area, "leave-notify-event", G_CALLBACK(preview_leave), NULL);
    g_signal_connect(area, "button-press-event", G_CALLBACK(preview_press), NULL);
    atk_object_set_name(gtk_widget_get_accessible(area), "Corner the widgets line up from");
    gtk_widget_set_tooltip_text(area, "Click a corner to line the widgets up from it");
    return area;
}

/* ---- The page ---- */

static void reset_positions(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    g_settings_reset(widget_settings(), "positions");
    fg_refresh_later();
}

static void open_source(GtkButton *button, gpointer data) {
    (void)button;
    g_free(shown);
    shown = g_strdup(data);
    fg_rebuild();
}

static void close_source(void) {
    g_clear_pointer(&shown, g_free);
}

void fg_widgets_select(const char *plugin) {
    g_free(shown);
    shown = g_strdup(plugin);
}

void fg_widgets_open_for(GtkButton *button, gpointer plugin) {
    (void)button;
    fg_widgets_select(plugin);
    fg_show_page(WIDGETS);
}

static void open_plugin_settings(GtkButton *button, gpointer data) {
    (void)button;
    fg_plugins_select(data);
    fg_show_page(PLUGINS);
}

static void enable_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (error) fg_error(error->message);
    fg_refresh_later();
}

static gboolean enable(GtkSwitch *widget, gboolean value, gpointer data) {
    (void)widget;
    if (bus) g_dbus_connection_call(bus, SERVICE, OBJECT, API, "SetEnabled", g_variant_new("(sb)", (char *)data, value),
                                    NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, enable_done, NULL);
    return FALSE;
}

static const char *where_text(const Source *s) {
    if (!s->enabled) return "Off";
    g_autofree char *where = placement_of(s->id, s->top_bar);
    if (g_str_equal(where, "desktop")) return "On the desktop";
    if (g_str_equal(where, "both")) return "In the top bar and on the desktop";
    return "In the top bar";
}

static const char *tint_for(const Source *s) {
    if (!s->enabled) return NULL;
    g_autofree char *where = placement_of(s->id, s->top_bar);
    return g_str_equal(where, "top-bar") ? "graphite" : "blue";
}

static void hidden_toggled(GtkSwitch *control, GParamSpec *property, gpointer data) {
    (void)property;
    const char *key = data;
    g_auto(GStrv) hidden = g_settings_get_strv(widget_settings(), "hidden");
    GStrvBuilder *list = g_strv_builder_new();
    for (guint n = 0; hidden[n]; n++)
        if (!g_str_equal(hidden[n], key)) g_strv_builder_add(list, hidden[n]);
    if (!gtk_switch_get_active(control)) g_strv_builder_add(list, key);
    g_auto(GStrv) updated = g_strv_builder_end(list);
    g_strv_builder_unref(list);
    g_settings_set_strv(widget_settings(), "hidden", (const char *const *)updated);
}

static void free_key(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static void size_changed(GtkComboBox *combo, gpointer data) {
    const char *size = gtk_combo_box_get_active_id(combo);
    if (size) map_set("sizes", data, size);
}

/* The widgets a running plugin offers right now, asked directly. */
static GVariant *offered(const char *plugin) {
    if (!bus) return NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, plugin, "/org/stillo/DesktopWidgets",
        "org.stillo.DesktopWidgets1", "GetWidgets", NULL, G_VARIANT_TYPE("(a(sa{sv}))"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
        800, NULL, NULL);
    return reply ? g_variant_get_child_value(reply, 0) : NULL;
}

static void source_page(GtkWidget *body, const Source *s) {
    fg_detail_header(s->name, close_source);
    GtkWidget *card = fg_group(body, "Plugin");
    GtkWidget *tile = fg_tile(s->icon, tint_for(s));
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-large");
    GList *inside = gtk_container_get_children(GTK_CONTAINER(tile));
    gtk_image_set_pixel_size(GTK_IMAGE(inside->data), 28);
    g_list_free(inside);
    GtkWidget *control = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(control), s->enabled);
    g_object_set_data_full(G_OBJECT(control), "plugin", g_strdup(s->id), g_free);
    g_signal_connect(control, "state-set", G_CALLBACK(enable), g_object_get_data(G_OBJECT(control), "plugin"));
    g_autofree char *spoken = g_strdup_printf("Turn %s on or off", s->name);
    atk_object_set_name(gtk_widget_get_accessible(control), spoken);
    fg_icon_row(card, tile, s->name, s->description, control, FALSE);

    if (s->top_bar) {
        card = fg_group(body, "Placement");
        fg_row(card, "Show in", "The top bar, the desktop behind your windows, or both.",
               fg_widget_placement_control(s->id));
    }

    card = fg_group(body, "Widgets");
    g_autoptr(GVariant) widgets = s->running ? offered(s->id) : NULL;
    if (!widgets || !g_variant_n_children(widgets)) {
        fg_row(card, s->enabled ? "No widgets yet" : "Turn the plugin on to see its widgets",
               s->enabled ? "The plugin has not offered a widget. It may still be starting." : NULL, NULL);
    } else {
        g_auto(GStrv) hidden = g_settings_get_strv(widget_settings(), "hidden");
        g_autoptr(GVariant) sizes = g_settings_get_value(widget_settings(), "sizes");
        g_autofree char *where = placement_of(s->id, s->top_bar);
        gboolean on_desktop = !g_str_equal(where, "top-bar");
        GVariantIter iter;
        const char *id;
        GVariant *content;
        g_variant_iter_init(&iter, widgets);
        while (g_variant_iter_next(&iter, "(&s@a{sv})", &id, &content)) {
            const char *title = id, *size = "small";
            g_variant_lookup(content, "title", "&s", &title);
            g_variant_lookup(content, "size", "&s", &size);
            g_autofree const char **offered_sizes = NULL;
            if (!g_variant_lookup(content, "sizes", "^a&s", &offered_sizes) || !offered_sizes[0]) {
                g_free(offered_sizes);
                offered_sizes = g_new0(const char *, 2);
                offered_sizes[0] = size;
            }
            char *key = g_strdup_printf("%s/%s", s->id, id);
            const char *chosen = NULL;
            /* A size dragged on the desktop is stored as grid cells, such as "6x3". */
            int custom_cols = 0, custom_rows = 0;
            char custom_end = 0;
            gboolean custom = g_variant_lookup(sizes, key, "&s", &chosen) &&
                              sscanf(chosen, "%dx%d%c", &custom_cols, &custom_rows, &custom_end) == 2;
            if (chosen && (custom || g_strv_contains(offered_sizes, chosen))) size = chosen;
            GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            if (g_strv_length((char **)offered_sizes) > 1 || custom) {
                GtkWidget *combo = gtk_combo_box_text_new();
                static const char *const names[][2] = {{"small", "Small"},     {"medium", "Medium"}, {"large", "Large"},
                                                       {"wide", "Wide"},       {"extra-large", "Extra Large"}};
                for (guint n = 0; n < G_N_ELEMENTS(names); n++)
                    if (g_strv_contains(offered_sizes, names[n][0]))
                        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), names[n][0], names[n][1]);
                if (custom) {
                    g_autofree char *label = g_strdup_printf("Custom (%d × %d)", custom_cols, custom_rows);
                    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), size, label);
                }
                gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), size);
                g_signal_connect_data(combo, "changed", G_CALLBACK(size_changed), g_strdup(key),
                                      free_key, 0);
                g_autofree char *spoken_size = g_strdup_printf("Size of %s", title);
                atk_object_set_name(gtk_widget_get_accessible(combo), spoken_size);
                gtk_widget_set_valign(combo, GTK_ALIGN_CENTER);
                gtk_box_pack_start(GTK_BOX(line), combo, FALSE, FALSE, 0);
            }
            GtkWidget *toggle = gtk_switch_new();
            gtk_switch_set_active(GTK_SWITCH(toggle), !g_strv_contains((const char *const *)hidden, key));
            gtk_widget_set_sensitive(toggle, on_desktop && s->enabled);
            gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
            g_signal_connect_data(toggle, "notify::active", G_CALLBACK(hidden_toggled), key, free_key, 0);
            g_autofree char *spoken_switch = g_strdup_printf("Show %s on the desktop", title);
            atk_object_set_name(gtk_widget_get_accessible(toggle), spoken_switch);
            gtk_box_pack_start(GTK_BOX(line), toggle, FALSE, FALSE, 0);
            fg_row(card, title, on_desktop ? NULL : "Shown in the top bar only. Choose Desktop or Both above.", line);
            g_variant_unref(content);
        }
    }
    GtkWidget *hint = gtk_label_new("Right-click a widget on the desktop to change its size or remove it.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);

    card = fg_group(body, "Settings");
    GtkWidget *more = gtk_button_new_with_label("Open");
    g_object_set_data_full(G_OBJECT(more), "plugin", g_strdup(s->id), g_free);
    g_signal_connect(more, "clicked", G_CALLBACK(open_plugin_settings), g_object_get_data(G_OBJECT(more), "plugin"));
    fg_row(card, "Plugin settings", "What the widget shows, such as the city or the feeds.", more);
}

static void open_sub(const char *sub) {
    fg_widgets_select(sub);
}

void fg_widgets_page(GtkWidget *body) {
    fg_subpages(WIDGETS, open_sub);
    if (!widget_settings()) {
        GtkWidget *group = fg_group(body, "Widgets");
        fg_row(group, "Widgets are unavailable", "This desktop's settings schema has no widget preferences.", NULL);
        return;
    }
    g_autoptr(GPtrArray) sources = read_sources();
    if (fg_indexing()) {
        /* Each plugin's page is found by the settings search too. */
        for (guint n = 0; sources && n < sources->len; n++) {
            Source *s = g_ptr_array_index(sources, n);
            fg_index_sub(s->id);
            fg_row(fg_group(body, s->name), s->name, s->description, NULL);
        }
        fg_index_sub(NULL);
    } else if (shown) {
        for (guint n = 0; sources && n < sources->len; n++) {
            Source *s = g_ptr_array_index(sources, n);
            if (g_str_equal(s->id, shown)) {
                source_page(body, s);
                return;
            }
        }
        close_source();
    }

    GtkWidget *intro = gtk_label_new("Widgets keep live information on the desktop, behind your windows. Plugins "
                                     "provide them, and you choose whether each plugin shows in the top bar, on "
                                     "the desktop or both.");
    gtk_label_set_line_wrap(GTK_LABEL(intro), TRUE);
    gtk_label_set_xalign(GTK_LABEL(intro), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(intro), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), intro, FALSE, FALSE, 0);

    GtkWidget *card = fg_group(body, "Desktop");
    GtkWidget *picture = preview();
    gtk_widget_set_margin_top(picture, 14);
    gtk_widget_set_margin_bottom(picture, 6);
    fg_card_add(card, picture);
    GtkWidget *control = gtk_switch_new();
    g_settings_bind(widget_settings(), "show-widgets", control, "active", G_SETTINGS_BIND_DEFAULT);
    g_signal_connect_swapped(control, "notify::active", G_CALLBACK(gtk_widget_queue_draw), picture);
    fg_row(card, "Show widgets on the desktop", NULL, control);
    GtkWidget *corner = gtk_combo_box_text_new();
    static const char *const corners[][2] = {{"top-right", "Top right"}, {"top-left", "Top left"},
                                             {"bottom-right", "Bottom right"}, {"bottom-left", "Bottom left"}};
    for (guint n = 0; n < G_N_ELEMENTS(corners); n++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(corner), corners[n][0], corners[n][1]);
    g_settings_bind(widget_settings(), "corner", corner, "active-id", G_SETTINGS_BIND_DEFAULT);
    g_signal_connect_swapped(corner, "changed", G_CALLBACK(gtk_widget_queue_draw), picture);
    fg_row(card, "Line up from", "New widgets fill the main display from this corner.", corner);
    GtkWidget *reset = gtk_button_new_with_label("Reset");
    g_autoptr(GVariant) moved = g_settings_get_value(widget_settings(), "positions");
    gtk_widget_set_sensitive(reset, g_variant_n_children(moved) > 0);
    g_signal_connect(reset, "clicked", G_CALLBACK(reset_positions), NULL);
    fg_row(card, "Arrangement", "Drag a widget on the desktop to move it, or its edge to resize it. Reset lines them all up again.", reset);
    GtkWidget *lock = gtk_switch_new();
    g_settings_bind(widget_settings(), "locked", lock, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Lock widgets", "Widgets stay where they are and can't be moved or resized. Clicks still open them.", lock);
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(widget_settings(), "settings-schema", &schema, NULL);
    if (g_settings_schema_has_key(schema, "spacing")) {
        GtkWidget *spacing = gtk_combo_box_text_new();
        static const char *const gaps[][2] = {{"compact", "Compact"}, {"standard", "Standard"}, {"roomy", "Roomy"}};
        for (guint n = 0; n < G_N_ELEMENTS(gaps); n++)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(spacing), gaps[n][0], gaps[n][1]);
        g_settings_bind(widget_settings(), "spacing", spacing, "active-id", G_SETTINGS_BIND_DEFAULT);
        fg_row(card, "Spacing", "The space between widgets on the grid.", spacing);
    }
    if (g_settings_schema_has_key(schema, "show-grid")) {
        GtkWidget *grid = gtk_switch_new();
        g_settings_bind(widget_settings(), "show-grid", grid, "active", G_SETTINGS_BIND_DEFAULT);
        fg_row(card, "Show grid while arranging",
               "Free spaces show faintly, and an outline marks where a widget will land.", grid);
    }

    card = fg_group(body, "Widgets");
    if (!sources) {
        fg_row(card, "Plugin host unavailable", "The desktop's plugin host is not running.", NULL);
        return;
    }
    if (!sources->len) fg_row(card, "No plugins with widgets", "Install a plugin that offers desktop widgets.", NULL);
    for (guint n = 0; n < sources->len; n++) {
        Source *s = g_ptr_array_index(sources, n);
        GtkWidget *row = fg_icon_row(card, fg_tile(s->icon, tint_for(s)), s->name, where_text(s), fg_chevron(), TRUE);
        g_object_set_data_full(G_OBJECT(row), "plugin", g_strdup(s->id), g_free);
        g_signal_connect(row, "clicked", G_CALLBACK(open_source), g_object_get_data(G_OBJECT(row), "plugin"));
    }
    GtkWidget *hint = gtk_label_new("More plugins with widgets can be installed in Plugins.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), hint, FALSE, FALSE, 0);
}
