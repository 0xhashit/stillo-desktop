// Settings > Trackpad & Mouse: pointing, scrolling and the trackpad gestures, as macOS lays out its
// Trackpad pane. Gestures live in org.stillo.desktop; pointing in GNOME's peripherals schemas, which both
// stillo-core backends apply to libinput devices.
#include "../motion/animation.h"
#include "settings.h"
#include <math.h>

static GSettings *schema_settings(const char *id, const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    if (!schema || (key && !g_settings_schema_has_key(schema, key)))
        return NULL;
    return g_settings_new_full(schema, NULL, NULL);
}

static void keep(GtkWidget *control, GSettings *settings) {
    g_object_set_data_full(G_OBJECT(control), "settings", g_object_ref(settings), g_object_unref);
}

static GtkWidget *bound_switch(GSettings *settings, const char *key) {
    GtkWidget *control = gtk_switch_new();
    g_settings_bind(settings, key, control, "active", G_SETTINGS_BIND_DEFAULT);
    keep(control, settings);
    return control;
}

static void labelled(GtkWidget *control, const char *title, const char *detail) {
    AtkObject *accessible = gtk_widget_get_accessible(control);
    atk_object_set_name(accessible, title);
    if (detail)
        atk_object_set_description(accessible, detail);
}

static void switch_row(GtkWidget *group, GSettings *settings, const char *key, const char *title, const char *detail) {
    GtkWidget *control = bound_switch(settings, key);
    labelled(control, title, detail);
    fg_row(group, title, detail, control);
}

static void speed_row(GtkWidget *group, GSettings *settings, const char *title) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, -1, 1, 0.05);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_widget_set_size_request(scale, 220, -1);
    gtk_scale_add_mark(GTK_SCALE(scale), -1, GTK_POS_BOTTOM, "Slow");
    gtk_scale_add_mark(GTK_SCALE(scale), 0, GTK_POS_BOTTOM, NULL);
    gtk_scale_add_mark(GTK_SCALE(scale), 1, GTK_POS_BOTTOM, "Fast");
    g_settings_bind(settings, "speed", gtk_range_get_adjustment(GTK_RANGE(scale)), "value", G_SETTINGS_BIND_DEFAULT);
    keep(scale, settings);
    labelled(scale, title, NULL);
    fg_row(group, title, NULL, scale);
}

/* ---- A small trackpad drawing per gesture: the fingers glide the way the gesture goes. ---- */

typedef struct {
    int fingers;          /* 0 draws the gesture's usual three, faded */
    double dx, dy;        /* direction of the swipe */
    gboolean both;        /* sideways: a two-headed arrow */
    double phase;
    guint tick;
} Sketch;

static gboolean sketch_tick(GtkWidget *area, double progress, gpointer data) {
    Sketch *s = data;
    if (progress >= 1) {
        s->phase = 0.5;
        s->tick = 0;
    } else {
        /* Glide for 70% of each 1.8 s pass, then hold. A two-way swipe returns. */
        double pass = s->both ? progress * 2 : progress;
        double phase = fg_ease(FG_SMOOTHSTEP, fmod(pass, 1) / 0.7);
        s->phase = pass >= 1 ? 1 - phase : phase;
    }
    gtk_widget_queue_draw(area);
    return G_SOURCE_CONTINUE;
}

static void reset_sketch(GtkSettings *settings, GParamSpec *property, GtkWidget *area) {
    (void)settings;
    (void)property;
    Sketch *s = g_object_get_data(G_OBJECT(area), "sketch");
    guint duration = s->fingers ? (s->both ? 3600 : 1800) : 0;
    fg_animate(area, &s->tick, duration, FG_LINEAR, TRUE, sketch_tick, s);
}

static gboolean draw_sketch(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Sketch *s = data;
    int w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA ink, accent = {0.039, 0.518, 1.0, 1};
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &ink);
    /* The pad. */
    double r = 7, x = 1.5, y = 1.5, pw = w - 3, ph = h - 3;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + pw - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + pw - r, y + ph - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + ph - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.07);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, ink.red, ink.green, ink.blue, 0.28);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    double phase = s->phase;
    int fingers = s->fingers ? s->fingers : 3;
    double travel = (s->dy ? h : w) * 0.34, spread = s->dy ? 10 : 9;
    double cx = w / 2.0 - s->dx * travel * (phase - 0.5);
    double cy = h / 2.0 - s->dy * travel * (phase - 0.5);
    double alpha = s->fingers ? 1.0 : 0.3;
    for (int i = 0; i < fingers; ++i) {
        double offset = (i - (fingers - 1) / 2.0) * spread;
        double fx = s->dy ? cx + offset : cx, fy = s->dy ? cy : cy + offset * 0.8;
        cairo_arc(cr, fx, fy, 3.6, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, alpha);
        cairo_fill(cr);
    }
    return FALSE;
}

static void sketch_gone(gpointer data) {
    g_free(data);
}

static GtkWidget *sketch_new(double dx, double dy, gboolean both) {
    Sketch *s = g_new0(Sketch, 1);
    s->dx = dx;
    s->dy = dy;
    s->both = both;
    GtkWidget *area = gtk_drawing_area_new();
    gtk_widget_set_size_request(area, 64, 44);
    gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
    g_signal_connect(area, "draw", G_CALLBACK(draw_sketch), s);
    g_object_set_data_full(G_OBJECT(area), "sketch", s, sketch_gone);
    s->phase = 0.5;
    g_signal_connect_object(gtk_widget_get_settings(area), "notify::gtk-enable-animations",
                            G_CALLBACK(reset_sketch), area, 0);
    return area;
}

/* ---- Finger choices: Off, three fingers, four fingers ---- */

static gboolean fingers_get(GValue *value, GVariant *variant, gpointer data) {
    (void)data;
    int n = g_variant_get_int32(variant);
    g_value_set_string(value, n == 3 ? "3" : n == 4 ? "4" : "0");
    return TRUE;
}

static GVariant *fingers_set(const GValue *value, const GVariantType *type, gpointer data) {
    (void)type;
    (void)data;
    return g_variant_new_int32(atoi(g_value_get_string(value)));
}

static void sketch_fingers(GtkComboBox *combo, gpointer data) {
    Sketch *s = g_object_get_data(G_OBJECT(data), "sketch");
    const char *id = gtk_combo_box_get_active_id(combo);
    s->fingers = id ? atoi(id) : 0;
    reset_sketch(NULL, NULL, GTK_WIDGET(data));
}

static void gesture_row(GtkWidget *group, GSettings *desktop, const char *key, const char *title, const char *detail,
                        const char *verb, double dx, double dy, gboolean both) {
    GtkWidget *sketch = sketch_new(dx, dy, both);
    GtkWidget *combo = gtk_combo_box_text_new();
    g_autofree char *three = g_strdup_printf("%s with three fingers", verb);
    g_autofree char *four = g_strdup_printf("%s with four fingers", verb);
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "0", "Off");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "3", three);
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "4", four);
    g_signal_connect(combo, "changed", G_CALLBACK(sketch_fingers), sketch);
    g_settings_bind_with_mapping(desktop, key, combo, "active-id", G_SETTINGS_BIND_DEFAULT, fingers_get, fingers_set,
                                 NULL, NULL);
    keep(combo, desktop);
    labelled(combo, title, detail);
    fg_icon_row(group, sketch, title, detail, combo, FALSE);
}

void fg_trackpad_page(GtkWidget *body, GSettings *desktop) {
    g_autoptr(GSettings) touchpad = schema_settings("org.gnome.desktop.peripherals.touchpad", "tap-to-click");
    g_autoptr(GSettings) mouse = schema_settings("org.gnome.desktop.peripherals.mouse", "natural-scroll");
    g_autoptr(GSettings) interface = schema_settings("org.gnome.desktop.interface", "enable-animations");

    g_autoptr(GSettingsSchema) desktop_schema = NULL;
    if (desktop)
        g_object_get(desktop, "settings-schema", &desktop_schema, NULL);
    if (desktop_schema && g_settings_schema_has_key(desktop_schema, "gesture-overview-fingers")) {
        GtkWidget *gestures = fg_group(body, "Gestures");
        gesture_row(gestures, desktop, "gesture-overview-fingers", "Overview",
                    "Swipe up to see every window, down to go back.", "Swipe up", 0, 1, FALSE);
        gesture_row(gestures, desktop, "gesture-workspace-fingers", "Switch workspaces",
                    "Swipe left for the next workspace, right for the previous one.", "Swipe left or right", 1, 0, TRUE);
        if (interface && !g_settings_get_boolean(interface, "enable-animations"))
            fg_row(gestures, "Reduce motion is on",
                   "Gestures switch when your fingers lift instead of following them. Turn it off under "
                   "Accessibility.", NULL);
        else
            fg_row(gestures, "Follows your fingers",
                   "The overview and workspaces move with your fingers and glide on when you let go. In the Xorg "
                   "session they switch when your fingers lift.", NULL);
    }

    if (touchpad) {
        GtkWidget *point = fg_group(body, "Trackpad");
        switch_row(point, touchpad, "tap-to-click", "Tap to click", "Tap with one finger to click, two to right-click.");
        switch_row(point, touchpad, "tap-and-drag", "Tap and drag", "Tap, then tap again and hold to drag.");
        speed_row(point, touchpad, "Tracking speed");
        switch_row(point, touchpad, "natural-scroll", "Natural scrolling", "Content follows your fingers.");
        switch_row(point, touchpad, "disable-while-typing", "Ignore while typing",
                   "Touches on the trackpad do nothing while you type.");
    }

    if (mouse) {
        GtkWidget *pointer = fg_group(body, "Mouse");
        speed_row(pointer, mouse, "Mouse tracking speed");
        switch_row(pointer, mouse, "natural-scroll", "Mouse natural scrolling",
                   "Content follows the wheel, as on the trackpad.");
    }
}
