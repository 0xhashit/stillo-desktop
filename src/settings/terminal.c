#include "settings.h"
#include <string.h>

/* Settings > Terminal: the options of Stillo Terminal (org.stillo.terminal), which ships as its own package. The
 * lists of themes, layouts and commands come from `stillo-terminal --list ...`, so they are never out of step. */

#ifdef STILLO_APP_PREFERENCES
/* The executable can have any name and need not be on PATH. */
#define TERMINAL_PROGRAM "/proc/self/exe"
#else
#define TERMINAL_PROGRAM "stillo-terminal"
#endif

static GSettings *term;
static gboolean showing_keys;
static char *recording_id;
static GtkWidget *recording_button;
static gulong recording_handler;

static GSettings *terminal_settings(void) {
#ifdef STILLO_APP_PREFERENCES
    extern GSettings *term_prefs;
    term = term_prefs;
#else
    if (term) return term;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, "org.stillo.terminal", TRUE) : NULL;
    if (schema) term = g_settings_new_full(schema, NULL, NULL);
#endif
    return term;
}

gboolean fg_terminal_available(void) {
    return terminal_settings() != NULL;
}

/* Lines of `stillo-terminal --list what`, each split at tabs. */
static GPtrArray *listing(const char *what) {
    GPtrArray *rows = g_ptr_array_new_with_free_func((GDestroyNotify)g_strfreev);
    g_autofree char *out = NULL;
    char *argv[] = {TERMINAL_PROGRAM, "--list", (char *)what, NULL};
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL,
                      NULL) || !out)
        return rows;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    for (guint i = 0; lines[i]; i++)
        if (*lines[i]) g_ptr_array_add(rows, g_strsplit(lines[i], "\t", -1));
    return rows;
}

static GtkWidget *bound_switch(const char *key) {
    GtkWidget *s = gtk_switch_new();
    gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
    g_settings_bind(term, key, s, "active", G_SETTINGS_BIND_DEFAULT);
    return s;
}

static void combo_changed(GtkComboBox *box, gpointer key) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_string(term, key, id);
}

static GtkWidget *bound_combo(const char *key, const char *const *ids, const char *const *labels) {
    GtkWidget *c = gtk_combo_box_text_new();
    for (guint i = 0; ids[i]; i++) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), ids[i], labels[i]);
    g_autofree char *now = g_settings_get_string(term, key);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(c), now);
    g_signal_connect(c, "changed", G_CALLBACK(combo_changed), (gpointer)key);
    gtk_widget_set_valign(c, GTK_ALIGN_CENTER);
    return c;
}

/* ---- themes: small previews of each, macOS-style ---- */

typedef struct {
    char *id, *bg, *fg, *accent;
} Swatch;

static void swatch_free(gpointer data, GClosure *closure) {
    (void)closure;
    Swatch *s = data;
    g_free(s->id); g_free(s->bg); g_free(s->fg); g_free(s->accent);
    g_free(s);
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static gboolean draw_swatch(GtkWidget *area, cairo_t *cr, Swatch *s) {
    double w = gtk_widget_get_allocated_width(area), h = gtk_widget_get_allocated_height(area);
    GdkRGBA bg, fg, accent;
    gdk_rgba_parse(&bg, s->bg);
    gdk_rgba_parse(&fg, s->fg);
    gdk_rgba_parse(&accent, s->accent);
    rounded(cr, 0.5, 0.5, w - 1, h - 1, 7);
    gdk_cairo_set_source_rgba(cr, &bg);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.35);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    /* Three lines of "text": a prompt, a command and output. */
    double y = 12, widths[] = {0.32, 0.55, 0.42};
    for (int i = 0; i < 3; i++, y += 9) {
        GdkRGBA c = i == 0 ? accent : fg;
        cairo_set_source_rgba(cr, c.red, c.green, c.blue, i == 2 ? 0.55 : 0.95);
        rounded(cr, 10, y, (w - 20) * widths[i], 4, 2);
        cairo_fill(cr);
    }
    return FALSE;
}

static void theme_picked(GtkFlowBox *box, GtkFlowBoxChild *child, gpointer unused) {
    (void)box; (void)unused;
    const char *id = g_object_get_data(G_OBJECT(child), "fg-theme");
    if (id) g_settings_set_string(term, "theme", id);
}

static GtkWidget *theme_grid(void) {
    g_autoptr(GPtrArray) themes = listing("themes");
    GtkWidget *flow = gtk_flow_box_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(flow), "fg-term-themes");
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_SINGLE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 6);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 3);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 10);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 10);
    g_autofree char *current = g_settings_get_string(term, "theme");
    for (guint i = 0; i < themes->len; i++) {
        char **t = themes->pdata[i];
        if (g_strv_length(t) < 5) continue;
        Swatch *s = g_new0(Swatch, 1);
        s->id = g_strdup(t[0]);
        s->bg = g_strdup(t[2]);
        s->fg = g_strdup(t[3]);
        s->accent = g_strdup(t[4]);
        GtkWidget *child = gtk_flow_box_child_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
        GtkWidget *area = gtk_drawing_area_new();
        gtk_widget_set_size_request(area, 96, 56);
        gtk_style_context_add_class(gtk_widget_get_style_context(area), "fg-term-swatch");
        g_signal_connect_data(area, "draw", G_CALLBACK(draw_swatch), s, swatch_free, 0);
        const char *name = i == 0 ? "Stillo" : t[1];
        GtkWidget *label = gtk_label_new(name);
        gtk_style_context_add_class(gtk_widget_get_style_context(label), "fg-detail");
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(box), area, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(child), box);
        g_object_set_data_full(G_OBJECT(child), "fg-theme", g_strdup(t[0]), g_free);
        g_autofree char *spoken = g_strdup_printf("%s theme%s", name, i == 0 ? ", follows Light or Dark" : "");
        atk_object_set_name(gtk_widget_get_accessible(child), spoken);
        gtk_container_add(GTK_CONTAINER(flow), child);
        if (g_str_equal(t[0], current)) gtk_flow_box_select_child(GTK_FLOW_BOX(flow), GTK_FLOW_BOX_CHILD(child));
    }
    g_signal_connect(flow, "child-activated", G_CALLBACK(theme_picked), NULL);
    return flow;
}

/* ---- font ---- */

static void font_set(GtkFontButton *button, gpointer unused) {
    (void)unused;
    g_autofree char *name = gtk_font_chooser_get_font(GTK_FONT_CHOOSER(button));
    if (name) g_settings_set_string(term, "font", name);
}

static void system_font_toggled(GObject *s, GParamSpec *spec, GtkWidget *button) {
    (void)spec;
    gboolean system = gtk_switch_get_active(GTK_SWITCH(s));
    gtk_widget_set_sensitive(button, !system);
    if (system) g_settings_set_string(term, "font", "");
    else font_set(GTK_FONT_BUTTON(button), NULL);
}

static gboolean monospace_only(const PangoFontFamily *family, const PangoFontFace *face, gpointer unused) {
    (void)face; (void)unused;
    return pango_font_family_is_monospace((PangoFontFamily *)family);
}

/* ---- status bar items ---- */

/* The terminal lists the hidden items, so items added later show up on their own. */
static void item_toggled(GtkSwitch *check, GParamSpec *pspec, const char *item) {
    (void)pspec;
    g_auto(GStrv) hidden = g_settings_get_strv(term, "status-hidden");
    GPtrArray *next = g_ptr_array_new();
    for (guint i = 0; hidden[i]; i++)
        if (!g_str_equal(hidden[i], item)) g_ptr_array_add(next, hidden[i]);
    if (!gtk_switch_get_active(check)) g_ptr_array_add(next, (gpointer)item);
    g_ptr_array_add(next, NULL);
    g_settings_set_strv(term, "status-hidden", (const char *const *)next->pdata);
    g_ptr_array_free(next, TRUE);
}

static GtkWidget *item_check(const char *item) {
    GtkWidget *check = gtk_switch_new();
    g_auto(GStrv) hidden = g_settings_get_strv(term, "status-hidden");
    gtk_switch_set_active(GTK_SWITCH(check), !g_strv_contains((const char *const *)hidden, item));
    gtk_widget_set_valign(check, GTK_ALIGN_CENTER);
    g_signal_connect(check, "notify::active", G_CALLBACK(item_toggled), (gpointer)item);
    return check;
}

/* ---- shortcuts subpage ---- */

static char *shortcut_of(const char *id, const char *fallback) {
    g_autoptr(GVariant) map = g_settings_get_value(term, "shortcuts");
    const char *custom = NULL;
    if (g_variant_lookup(map, id, "&s", &custom)) return g_strdup(custom);
    return g_strdup(fallback);
}

static char *label_of(const char *accel) {
    if (!accel || !*accel) return g_strdup("Off");
    guint key = 0;
    GdkModifierType mods = 0;
    gtk_accelerator_parse(accel, &key, &mods);
    if (!key) return g_strdup(accel);
    /* The terminal writes Ctrl+Shift+X, so this page does too. */
    GString *s = g_string_new(NULL);
    if (mods & GDK_CONTROL_MASK) g_string_append(s, "Ctrl+");
    if (mods & GDK_MOD1_MASK) g_string_append(s, "Alt+");
    if (mods & GDK_SHIFT_MASK) g_string_append(s, "Shift+");
    if (mods & (GDK_SUPER_MASK | GDK_MOD4_MASK)) g_string_append(s, "Super+");
    g_autofree char *base = gtk_accelerator_get_label(key, 0);
    g_string_append(s, base);
    return g_string_free(s, FALSE);
}

static void set_shortcut(const char *id, const char *accel) {
    g_autoptr(GVariant) map = g_settings_get_value(term, "shortcuts");
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{ss}"));
    GVariantIter iter;
    const char *k, *v;
    g_variant_iter_init(&iter, map);
    while (g_variant_iter_next(&iter, "{&s&s}", &k, &v))
        if (!g_str_equal(k, id)) g_variant_builder_add(&b, "{ss}", k, v);
    if (accel) g_variant_builder_add(&b, "{ss}", id, accel);
    g_settings_set_value(term, "shortcuts", g_variant_builder_end(&b));
}

static void stop_recording(void) {
    if (recording_handler && fg_settings_window) g_signal_handler_disconnect(fg_settings_window, recording_handler);
    recording_handler = 0;
    g_clear_pointer(&recording_id, g_free);
    recording_button = NULL;
    gdk_seat_ungrab(gdk_display_get_default_seat(gdk_display_get_default()));
    fg_refresh_later();
}

static gboolean recording_key(GtkWidget *widget, GdkEventKey *event, gpointer unused) {
    (void)widget; (void)unused;
    if (!recording_id || event->is_modifier) return TRUE;
    GdkModifierType state = event->state & gtk_accelerator_get_default_mod_mask();
    if (event->keyval == GDK_KEY_Escape && !state) {
        stop_recording();
        return TRUE;
    }
    if (event->keyval == GDK_KEY_BackSpace && !state) {
        set_shortcut(recording_id, "");
        stop_recording();
        return TRUE;
    }
    guint keyval = gdk_keyval_to_lower(event->keyval);
    if (!(state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK)) && !(keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F35))
        return TRUE; /* plain keys are for typing */
    g_autofree char *name = gtk_accelerator_name(keyval, state);
    set_shortcut(recording_id, name);
    stop_recording();
    return TRUE;
}

static void record_clicked(GtkButton *button, gpointer unused) {
    (void)unused;
    const char *id = g_object_get_data(G_OBJECT(button), "fg-action");
    if (recording_id && g_str_equal(recording_id, id)) {
        stop_recording();
        return;
    }
    if (recording_id) stop_recording();
    recording_id = g_strdup(id);
    recording_button = GTK_WIDGET(button);
    gtk_button_set_label(button, "Type a shortcut…");
    gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(button)), "fg-recording");
    recording_handler = g_signal_connect(fg_settings_window, "key-press-event", G_CALLBACK(recording_key), NULL);
    gdk_seat_grab(gdk_display_get_default_seat(gdk_display_get_default()),
                  gtk_widget_get_window(GTK_WIDGET(fg_settings_window)), GDK_SEAT_CAPABILITY_KEYBOARD, FALSE, NULL,
                  NULL, NULL, NULL);
}

static void reset_clicked(GtkButton *button, gpointer unused) {
    (void)unused;
    set_shortcut(g_object_get_data(G_OBJECT(button), "fg-action"), NULL);
    fg_refresh_later();
}

static void reset_all(GtkButton *button, gpointer unused) {
    (void)button; (void)unused;
    g_settings_reset(term, "shortcuts");
    g_settings_reset(term, "leader-key");
    fg_refresh_later();
}

static void leader_changed(GtkComboBox *box, gpointer unused) {
    (void)unused;
    const char *id = gtk_combo_box_get_active_id(box);
    if (id) g_settings_set_string(term, "leader-key", g_str_equal(id, "off") ? "" : id);
}

static void back_from_keys(void) {
    showing_keys = FALSE;
    if (recording_id) stop_recording();
}

static void keys_page(GtkWidget *body) {
    fg_detail_header("Terminal Shortcuts", back_from_keys);
#ifndef STILLO_APP_PREFERENCES
    fg_index_sub("keys");
#endif
    GtkWidget *card = fg_group(body, "Leader key");
    GtkWidget *leader = gtk_combo_box_text_new();
    const char *leaders[][2] = {{"<Control>b", "Ctrl+B (as in tmux)"}, {"<Control>a", "Ctrl+A (as in GNU screen)"},
                                {"<Control>space", "Ctrl+Space"}, {"<Control>backslash", "Ctrl+\\"}, {"off", "Off"}};
    for (guint i = 0; i < G_N_ELEMENTS(leaders); i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(leader), leaders[i][0], leaders[i][1]);
    g_autofree char *now = g_settings_get_string(term, "leader-key");
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(leader), *now ? now : "off")) {
        g_autofree char *label = label_of(now);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(leader), now, label);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(leader), now);
    }
    g_signal_connect(leader, "changed", G_CALLBACK(leader_changed), NULL);
    gtk_widget_set_valign(leader, GTK_ALIGN_CENTER);
    fg_row(card, "Leader", "Press it, then a key: % splits right, \" splits down, h j k l move between panes. "
                           "Pressing it twice sends it to the program.", leader);
    g_autoptr(GPtrArray) actions = listing("actions");
    const char *group = NULL;
    for (guint i = 0; i < actions->len; i++) {
        char **a = actions->pdata[i];
        if (g_strv_length(a) < 5) continue;
        if (!group || !g_str_equal(group, a[2])) {
            group = a[2];
            card = fg_group(body, group);
        }
        g_autofree char *accel = shortcut_of(a[0], a[3]);
        gboolean changed = g_strcmp0(accel, a[3]) != 0;
        g_autofree char *label = recording_id && g_str_equal(recording_id, a[0]) ? g_strdup("Type a shortcut…")
                                                                                  : label_of(accel);
        GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *keys = gtk_button_new_with_label(label);
        gtk_style_context_add_class(gtk_widget_get_style_context(keys), "fg-term-keys");
        g_object_set_data_full(G_OBJECT(keys), "fg-action", g_strdup(a[0]), g_free);
        g_autofree char *spoken = g_strdup_printf("%s shortcut, %s", a[1], label);
        atk_object_set_name(gtk_widget_get_accessible(keys), spoken);
        gtk_widget_set_tooltip_text(keys, "Click, then type the new shortcut. Escape cancels; Backspace turns it off.");
        g_signal_connect(keys, "clicked", G_CALLBACK(record_clicked), NULL);
        if (changed) {
            GtkWidget *reset = gtk_button_new_from_icon_name("edit-undo-symbolic", GTK_ICON_SIZE_MENU);
            gtk_button_set_relief(GTK_BUTTON(reset), GTK_RELIEF_NONE);
            gtk_widget_set_tooltip_text(reset, "Back to the default");
            g_autofree char *rs = g_strdup_printf("Reset %s shortcut", a[1]);
            atk_object_set_name(gtk_widget_get_accessible(reset), rs);
            g_object_set_data_full(G_OBJECT(reset), "fg-action", g_strdup(a[0]), g_free);
            g_signal_connect(reset, "clicked", G_CALLBACK(reset_clicked), NULL);
            gtk_box_pack_start(GTK_BOX(controls), reset, FALSE, FALSE, 0);
        }
        gtk_box_pack_start(GTK_BOX(controls), keys, FALSE, FALSE, 0);
        gtk_widget_set_valign(controls, GTK_ALIGN_CENTER);
        g_autofree char *detail = NULL;
        if (*a[4] && *now) {
            g_autofree char *lead = label_of(now);
            guint key = gdk_keyval_from_name(a[4]);
            gunichar c = gdk_keyval_to_unicode(key);
            char buf[8] = {0};
            if (c) g_unichar_to_utf8(c, buf);
            detail = g_strdup_printf("Also %s, then %s", lead, c ? buf : a[4]);
        }
        fg_row(card, a[1], detail, controls);
    }
    card = fg_group(body, "Defaults");
    GtkWidget *all = gtk_button_new_with_label("Reset All");
    g_signal_connect(all, "clicked", G_CALLBACK(reset_all), NULL);
    gtk_widget_set_valign(all, GTK_ALIGN_CENTER);
    fg_row(card, "Reset all terminal shortcuts", "The leader key and every shortcut go back to Stillo's defaults.", all);
}

static void open_keys(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    showing_keys = TRUE;
    fg_rebuild();
}

#ifndef STILLO_APP_PREFERENCES
static void open_sub(const char *sub) {
    showing_keys = sub && g_str_equal(sub, "keys");
}
#endif
static void changed(GSettings *s, const char *key, gpointer unused) {
    (void)s; (void)unused;
    /* Most controls are bound; these change what the page shows. */
    if (g_str_equal(key, "shortcuts") || g_str_equal(key, "leader-key") || g_str_equal(key, "font") ||
        g_str_equal(key, "status-bar"))
        fg_refresh_later();
}

#ifndef STILLO_APP_PREFERENCES
static void show_clipboard(GtkButton *b, gpointer unused) {
    (void)b; (void)unused;
    fg_show_page(CLIPBOARD);
}
#endif
static char *percent(GtkScale *scale, double value, gpointer unused) {
    (void)scale; (void)unused;
    return g_strdup_printf("%.0f%%", value * 100);
}

void fg_terminal_page(GtkWidget *body) {
#ifndef STILLO_APP_PREFERENCES
    fg_subpages(TERMINAL, open_sub);
#endif
    if (!terminal_settings()) {
        GtkWidget *card = fg_group(body, "Stillo Terminal");
        fg_row(card, "Stillo Terminal is not installed", "Install the stillo-terminal package to set it up here.", NULL);
        return;
    }
    static gboolean watching;
    if (!watching) {
        watching = TRUE;
        g_signal_connect(term, "changed", G_CALLBACK(changed), NULL);
    }
    if (showing_keys && !fg_indexing()) {
        keys_page(body);
        return;
    }
#ifndef STILLO_APP_PREFERENCES
    if (fg_indexing()) {
        /* The search index includes the shortcuts subpage. */
        GtkWidget *hidden = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        keys_page(hidden);
        gtk_widget_destroy(hidden);
        fg_index_sub(NULL);
    }
#endif
    GtkWidget *card = fg_group(body, "Theme");
    GtkWidget *grid = theme_grid();
    gtk_widget_set_margin_top(grid, 10);
    gtk_widget_set_margin_bottom(grid, 10);
    gtk_widget_set_margin_start(grid, 12);
    gtk_widget_set_margin_end(grid, 12);
    fg_card_add(card, grid);
    fg_row(card, "Colors", "The Stillo theme follows the system light or dark preference.", NULL);

    card = fg_group(body, "Text");
    g_autofree char *font = g_settings_get_string(term, "font");
    GtkWidget *font_button = gtk_font_button_new();
    gtk_font_chooser_set_filter_func(GTK_FONT_CHOOSER(font_button), monospace_only, NULL, NULL);
    gtk_font_chooser_set_font(GTK_FONT_CHOOSER(font_button), *font ? font : "Monospace 11");
    gtk_widget_set_sensitive(font_button, *font != 0);
    gtk_widget_set_valign(font_button, GTK_ALIGN_CENTER);
    g_signal_connect(font_button, "font-set", G_CALLBACK(font_set), NULL);
    GtkWidget *system = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(system), *font == 0);
    gtk_widget_set_valign(system, GTK_ALIGN_CENTER);
    g_signal_connect(system, "notify::active", G_CALLBACK(system_font_toggled), font_button);
    fg_row(card, "Use the system monospace font", NULL, system);
    fg_row(card, "Font", "Ctrl+plus and Ctrl+minus change the size in an open terminal.", font_button);
    const char *shape_ids[] = {"block", "ibeam", "underline", NULL};
    const char *shape_labels[] = {"Block", "Bar", "Underline", NULL};
    fg_row(card, "Cursor", NULL, bound_combo("cursor-shape", shape_ids, shape_labels));
    fg_row(card, "Blinking cursor", NULL, bound_switch("cursor-blink"));
    fg_row(card, "Bright bold text", "Show bold text in the theme's bright colors.", bound_switch("bold-is-bright"));

    card = fg_group(body, "Window");
    GtkWidget *opacity = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.5, 1.0, 0.05);
    gtk_widget_set_size_request(opacity, 200, -1);
    gtk_scale_set_value_pos(GTK_SCALE(opacity), GTK_POS_RIGHT);
    g_signal_connect(opacity, "format-value", G_CALLBACK(percent), NULL);
    g_settings_bind(term, "opacity", gtk_range_get_adjustment(GTK_RANGE(opacity)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(opacity), "Background opacity");
    fg_row(card, "Background opacity", "Below 100%, the desktop shows through the terminal.", opacity);
    fg_row(card, "Dim inactive panes", "In a split tab, the panes without the keyboard are shown dimmer.",
           bound_switch("dim-inactive-panes"));
    fg_row(card, "Show tabs with one tab", "When off, a single tab reads as the window title.", bound_switch("tabs-always"));
    fg_row(card, "Reopen windows and tabs", "Windows, tabs, splits and folders come back when the terminal starts.",
           bound_switch("restore-session"));
    g_autoptr(GPtrArray) layouts = listing("layouts");
    GPtrArray *ids = g_ptr_array_new(), *labels = g_ptr_array_new();
    g_ptr_array_add(ids, "");
    g_ptr_array_add(labels, "One pane");
    for (guint i = 0; i < layouts->len; i++) {
        char **l = layouts->pdata[i];
        if (g_strv_length(l) < 2 || g_str_equal(l[0], "single")) continue;
        g_ptr_array_add(ids, l[0]);
        g_ptr_array_add(labels, l[1]);
    }
    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);
    fg_row(card, "New terminals open with", "Used when nothing is reopened. Save layouts in the terminal with Ctrl+Shift+L.",
           bound_combo("default-layout", (const char *const *)ids->pdata, (const char *const *)labels->pdata));
    g_ptr_array_free(ids, TRUE);
    g_ptr_array_free(labels, TRUE);
    fg_row(card, "Ask before closing", "When a program is still running in the tab or window.", bound_switch("confirm-close"));

    card = fg_group(body, "Status bar");
    fg_row(card, "Show the status bar", NULL, bound_switch("status-bar"));
    if (g_settings_get_boolean(term, "status-bar") || fg_indexing()) {
        const char *items[][3] = {
            {"command", "Program", "The shell, or the program running and how long it has run."},
            {"folder", "Folder", "The folder of the pane; click it to open it in Files."},
            {"git", "Git branch", "Orange with a dot when there are changes."},
            {"ssh", "SSH host", "While an SSH session runs in the pane."},
            {"tabs", "Tabs", "Which tab is open, when there are several; click for the overview."},
            {"panes", "Panes", "Which pane has the keyboard, in a split tab."},
            {"size", "Size", "Columns and rows of the pane."},
            {"battery", "Battery", "On laptops."},
            {"host", "User and computer", "Who you are signed in as, and on which computer."},
            {"clock", "Clock", "The time."},
            {"hint", "Command palette", "A reminder of its shortcut."},
        };
        for (guint i = 0; i < G_N_ELEMENTS(items); i++) fg_row(card, items[i][1], items[i][2], item_check(items[i][0]));
    }

    card = fg_group(body, "Behavior");
    GtkWidget *scrollback = gtk_spin_button_new_with_range(0, 1000000, 1000);
    g_settings_bind(term, "scrollback", scrollback, "value", G_SETTINGS_BIND_DEFAULT);
    gtk_widget_set_valign(scrollback, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(scrollback), "Scrollback lines");
    fg_row(card, "Scrollback", "Lines kept for scrolling back and for Find.", scrollback);
    fg_row(card, "Copy on select", "Selected text goes to the clipboard at once.", bound_switch("copy-on-select"));
    fg_row(card, "Trim copied lines", "Copy without the spaces at the ends of lines.", bound_switch("trim-copy"));
    fg_row(card, "Bell sound", NULL, bound_switch("audible-bell"));
    fg_row(card, "Notify on bell", "When a tab you are not looking at rings the bell.", bound_switch("bell-notification"));
    fg_row(card, "Notify when long commands finish", "For commands of 10 seconds or more, while you look elsewhere.",
           bound_switch("notify-long-commands"));
#ifdef STILLO_APP_PREFERENCES
    fg_clipboard_page(body, term);
#else
    GtkWidget *paste = gtk_button_new_with_label("Clipboard Settings");
    g_signal_connect(paste, "clicked", G_CALLBACK(show_clipboard), NULL);
    gtk_widget_set_valign(paste, GTK_ALIGN_CENTER);
    fg_row(card, "Right-click and clipboard history", "Paste on right-click and the history button are in Clipboard.", paste);

#endif
    card = fg_group(body, "Keyboard");
    GtkWidget *row = fg_icon_row(card, fg_tile("input-keyboard-symbolic", "gray"), "Terminal Shortcuts",
                                 "New tab, splits, panes, find, layouts and the leader key", fg_chevron(), TRUE);
    if (row) g_signal_connect(row, "clicked", G_CALLBACK(open_keys), NULL);
}
