/* Apps: an app's details and its profiles (isolated instances, see src/shell/profiles.h), opened from the
 * dock's Details and Profiles items. The shell watches app-profiles.ini, so every change applies at once. */
#include "settings.h"
#include <gio/gdesktopappinfo.h>
#include <string.h>

static const char *const isolation_names[] = {"auto", "user-data-dir", "xdg", "home"};
static char *chosen; /* desktop id shown on the page */

void fg_apps_select(const char *desktop_id) {
    g_free(chosen);
    chosen = g_strdup(desktop_id);
}

static char *config_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "app-profiles.ini", NULL);
}

static GKeyFile *load(void) {
    GKeyFile *file = g_key_file_new();
    g_autofree char *path = config_path();
    g_key_file_load_from_file(file, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    return file;
}

static void store(GKeyFile *file) {
    g_autofree char *path = config_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(file, path, &error))
        fg_error(error->message);
}

static GPtrArray *profiles_of(GKeyFile *file, const char *id) {
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    gsize count = 0;
    g_auto(GStrv) list = g_key_file_get_string_list(file, id, "Profiles", &count, NULL);
    for (gsize i = 0; i < count; i++) {
        g_strstrip(list[i]);
        gboolean seen = !*list[i];
        for (guint j = 0; !seen && j < names->len; j++)
            seen = g_str_equal(names->pdata[j], list[i]);
        if (!seen)
            g_ptr_array_add(names, g_strdup(list[i]));
    }
    return names;
}

/* Writes the profile list, keeping Main and Isolation unless given. */
static void save_profiles(const char *id, GPtrArray *names, const char *main, int isolation) {
    g_autoptr(GKeyFile) file = load();
    if (!names->len) {
        g_key_file_remove_group(file, id, NULL);
    } else {
        g_key_file_set_string_list(file, id, "Profiles", (const char *const *)names->pdata, names->len);
        if (main)
            g_key_file_set_string(file, id, "Main", main);
        if (isolation >= 0)
            g_key_file_set_string(file, id, "Isolation", isolation_names[isolation]);
    }
    store(file);
}

/* ---- Profile borders: BorderColors=<profile>=#rrggbb;... (read by both window managers) ---- */

static const char *const border_colors[][2] = {
    {"#0a84ff", "Blue"}, {"#bf5af2", "Purple"}, {"#ff375f", "Pink"}, {"#ff453a", "Red"}, {"#ff9f0a", "Orange"},
    {"#ffd60a", "Yellow"}, {"#30d158", "Green"}, {"#40c8e0", "Teal"}, {"#8e8e93", "Graphite"},
};

/* The saved colour for a profile, lower-case "#rrggbb", or NULL. */
static char *border_of(GKeyFile *file, const char *id, const char *profile) {
    g_auto(GStrv) entries = g_key_file_get_string_list(file, id, "BorderColors", NULL, NULL);
    for (char **e = entries; e && *e; e++) {
        char *equals = strrchr(*e, '=');
        if (!equals)
            continue;
        *equals = '\0';
        if (g_str_equal(g_strstrip(*e), profile)) {
            GdkRGBA rgba;
            if (!gdk_rgba_parse(&rgba, g_strstrip(equals + 1)))
                return NULL;
            return g_strdup_printf("#%02x%02x%02x", (int)(rgba.red * 255 + .5), (int)(rgba.green * 255 + .5),
                                   (int)(rgba.blue * 255 + .5));
        }
    }
    return NULL;
}

/* Sets (color non-NULL) or clears a profile's border colour. */
static void save_border(const char *id, const char *profile, const char *color) {
    g_autoptr(GKeyFile) file = load();
    g_auto(GStrv) entries = g_key_file_get_string_list(file, id, "BorderColors", NULL, NULL);
    g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_free);
    for (char **e = entries; e && *e; e++) {
        g_autofree char *name = g_strdup(*e);
        char *equals = strrchr(name, '=');
        if (equals)
            *equals = '\0';
        if (equals && !g_str_equal(g_strstrip(name), profile))
            g_ptr_array_add(next, g_strdup(*e));
    }
    if (color)
        g_ptr_array_add(next, g_strdup_printf("%s=%s", profile, color));
    if (next->len)
        g_key_file_set_string_list(file, id, "BorderColors", (const char *const *)next->pdata, next->len);
    else
        g_key_file_remove_key(file, id, "BorderColors", NULL);
    store(file);
}

static gboolean draw_swatch(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    const char *color = g_object_get_data(G_OBJECT(widget), "color");
    int w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget);
    double r = MIN(w, h) / 2.0 - 1;
    cairo_arc(cr, w / 2.0, h / 2.0, r, 0, 2 * G_PI);
    GdkRGBA rgba;
    if (color && gdk_rgba_parse(&rgba, color)) {
        gdk_cairo_set_source_rgba(cr, &rgba);
        cairo_fill(cr);
    } else {
        /* No border: an empty ring with a slash. */
        GdkRGBA ink;
        gtk_style_context_get_color(gtk_widget_get_style_context(widget), GTK_STATE_FLAG_NORMAL, &ink);
        ink.alpha *= 0.55;
        gdk_cairo_set_source_rgba(cr, &ink);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);
        cairo_move_to(cr, w / 2.0 - r * 0.7, h / 2.0 + r * 0.7);
        cairo_line_to(cr, w / 2.0 + r * 0.7, h / 2.0 - r * 0.7);
        cairo_stroke(cr);
    }
    return FALSE;
}

static void set_swatch(GtkWidget *swatch, const char *color) {
    g_object_set_data_full(G_OBJECT(swatch), "color", g_strdup(color), g_free);
    gtk_widget_queue_draw(swatch);
}

static void border_changed(GtkComboBox *box, gpointer data) {
    GtkWidget *swatch = data;
    const char *profile = g_object_get_data(G_OBJECT(box), "profile");
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || g_object_get_data(G_OBJECT(box), "loading"))
        return;
    if (g_str_equal(id, "custom")) {
        /* Pick any colour; the previous choice stays if the chooser is cancelled. */
        const char *before = g_object_get_data(G_OBJECT(swatch), "color");
        GtkWidget *dialog = gtk_color_chooser_dialog_new("Border Colour",
                                                         GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(box))));
        gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(dialog), FALSE);
        GdkRGBA rgba;
        if (before && gdk_rgba_parse(&rgba, before))
            gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(dialog), &rgba);
        g_autofree char *chosen_color = NULL;
        if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
            gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(dialog), &rgba);
            chosen_color = g_strdup_printf("#%02x%02x%02x", (int)(rgba.red * 255 + .5), (int)(rgba.green * 255 + .5),
                                           (int)(rgba.blue * 255 + .5));
        }
        gtk_widget_destroy(dialog);
        if (!chosen_color) {
            g_object_set_data(G_OBJECT(box), "loading", GINT_TO_POINTER(1));
            if (!before || !gtk_combo_box_set_active_id(box, before))
                gtk_combo_box_set_active_id(box, "");
            g_object_set_data(G_OBJECT(box), "loading", NULL);
            return;
        }
        save_border(chosen, profile, chosen_color);
        fg_refresh_later(); /* shows the new custom colour in the list */
        return;
    }
    save_border(chosen, profile, *id ? id : NULL);
    set_swatch(swatch, *id ? id : NULL);
}

/* The colour menu of one profile: no border, a few system colours, or a custom one. */
static GtkWidget *border_picker(GKeyFile *file, const char *id, const char *profile) {
    g_autofree char *color = border_of(file, id, profile);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *swatch = gtk_drawing_area_new();
    gtk_widget_set_size_request(swatch, 16, 16);
    gtk_widget_set_valign(swatch, GTK_ALIGN_CENTER);
    g_signal_connect(swatch, "draw", G_CALLBACK(draw_swatch), NULL);
    set_swatch(swatch, color);
    GtkWidget *combo = gtk_combo_box_text_new();
    g_autofree char *label = g_strdup_printf("Window border for %s", profile);
    atk_object_set_name(gtk_widget_get_accessible(combo), label);
    g_object_set_data_full(G_OBJECT(combo), "profile", g_strdup(profile), g_free);
    g_object_set_data(G_OBJECT(combo), "loading", GINT_TO_POINTER(1));
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "", "No border");
    gboolean known = !color;
    for (guint i = 0; i < G_N_ELEMENTS(border_colors); i++) {
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), border_colors[i][0], border_colors[i][1]);
        known |= color && g_str_equal(color, border_colors[i][0]);
    }
    if (!known) {
        g_autofree char *custom = g_strdup_printf("Custom (%s)", color);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), color, custom);
    }
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "custom", "Other Colour…");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), color ? color : "");
    g_object_set_data(G_OBJECT(combo), "loading", NULL);
    g_signal_connect(combo, "changed", G_CALLBACK(border_changed), swatch);
    gtk_box_pack_start(GTK_BOX(box), swatch, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), combo, FALSE, FALSE, 0);
    return box;
}

static void remove_profile(GtkButton *button, gpointer data) {
    (void)data;
    const char *name = g_object_get_data(G_OBJECT(button), "profile");
    g_autoptr(GKeyFile) file = load();
    g_autoptr(GPtrArray) names = profiles_of(file, chosen);
    for (guint i = 0; i < names->len; i++)
        if (g_str_equal(names->pdata[i], name))
            g_ptr_array_remove_index(names, i--);
    g_autofree char *main = g_key_file_get_string(file, chosen, "Main", NULL);
    save_profiles(chosen, names, main && g_str_equal(g_strstrip(main), name) ? "" : NULL, -1);
    if (names->len)
        save_border(chosen, name, NULL);
    fg_refresh_later();
}

static void add_profile(GtkWidget *widget, gpointer data) {
    GtkEntry *entry = GTK_ENTRY(data);
    GtkWidget *error = g_object_get_data(G_OBJECT(entry), "error");
    (void)widget;
    g_autofree char *name = g_strstrip(g_strdup(gtk_entry_get_text(entry)));
    g_autoptr(GKeyFile) file = load();
    g_autoptr(GPtrArray) names = profiles_of(file, chosen);
    const char *problem = NULL;
    if (!*name)
        problem = "Type a name for the profile.";
    else if (strpbrk(name, ";[]\n"))
        problem = "A profile name cannot contain ; [ or ].";
    else if (g_utf8_strlen(name, -1) > 40)
        problem = "Use a name of at most 40 characters.";
    for (guint i = 0; !problem && i < names->len; i++)
        if (g_utf8_collate(names->pdata[i], name) == 0)
            problem = "There is already a profile with this name.";
    if (problem) {
        gtk_label_set_text(GTK_LABEL(error), problem);
        gtk_widget_show(error);
        return;
    }
    gboolean first = names->len == 0;
    g_ptr_array_add(names, g_steal_pointer(&name));
    save_profiles(chosen, names, first ? names->pdata[0] : NULL, first ? 0 : -1);
    fg_refresh_later();
}

static void main_changed(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || g_object_get_data(G_OBJECT(box), "loading"))
        return;
    g_autoptr(GKeyFile) file = load();
    g_autoptr(GPtrArray) names = profiles_of(file, chosen);
    save_profiles(chosen, names, id, -1);
}

static void isolation_changed(GtkComboBox *box, gpointer data) {
    (void)data;
    int i = gtk_combo_box_get_active(box);
    if (i < 0 || g_object_get_data(G_OBJECT(box), "loading"))
        return;
    g_autoptr(GKeyFile) file = load();
    g_autoptr(GPtrArray) names = profiles_of(file, chosen);
    save_profiles(chosen, names, NULL, i);
}

static void app_changed(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || g_strcmp0(id, chosen) == 0)
        return;
    fg_apps_select(id);
    fg_refresh_later();
}

static gint by_name(gconstpointer a, gconstpointer b) {
    return g_utf8_collate(g_app_info_get_display_name(*(GAppInfo **)a), g_app_info_get_display_name(*(GAppInfo **)b));
}

static GtkWidget *wrapped(const char *text, const char *style) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 56);
    gtk_label_set_selectable(GTK_LABEL(l), TRUE);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(l), style);
    return l;
}

static void detail(GtkWidget *group, const char *title, const char *value) {
    if (value && *value)
        fg_row(group, title, value, NULL);
}

void fg_apps_page(GtkWidget *body) {
    /* Every app with a launcher, alphabetically. */
    GList *all = g_app_info_get_all();
    GPtrArray *apps = g_ptr_array_new_with_free_func(g_object_unref);
    for (GList *a = all; a; a = a->next)
        if (G_IS_DESKTOP_APP_INFO(a->data) && g_app_info_should_show(a->data))
            g_ptr_array_add(apps, g_object_ref(a->data));
    g_list_free_full(all, g_object_unref);
    g_ptr_array_sort(apps, by_name);
    GDesktopAppInfo *app = NULL;
    for (guint i = 0; chosen && i < apps->len; i++)
        if (g_str_equal(g_app_info_get_id(apps->pdata[i]), chosen))
            app = apps->pdata[i];
    if (!app && apps->len) {
        app = apps->pdata[0];
        fg_apps_select(g_app_info_get_id(G_APP_INFO(app)));
    }

    GtkWidget *picker = gtk_combo_box_text_new();
    for (guint i = 0; i < apps->len; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(picker), g_app_info_get_id(apps->pdata[i]),
                                  g_app_info_get_display_name(apps->pdata[i]));
    gtk_combo_box_set_wrap_width(GTK_COMBO_BOX(picker), 3);
    if (chosen)
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(picker), chosen);
    g_signal_connect(picker, "changed", G_CALLBACK(app_changed), NULL);
    fg_row(fg_group(body, "App"), "App", "Choose an app to see its details and profiles.", picker);
    if (!app) {
        g_ptr_array_unref(apps);
        return;
    }
    GAppInfo *info = G_APP_INFO(app);
    const char *id = g_app_info_get_id(info);

    /* The app's heading: icon, name and description. */
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    GIcon *icon = g_app_info_get_icon(info);
    GtkWidget *image = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DIALOG)
                            : gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 64);
    gtk_box_pack_start(GTK_BOX(head), image, FALSE, FALSE, 0);
    GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(names, GTK_ALIGN_CENTER);
    GtkWidget *name = wrapped(g_app_info_get_display_name(info), "fg-app-name");
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_scale_new(1.5));
    pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
    gtk_label_set_attributes(GTK_LABEL(name), attrs);
    pango_attr_list_unref(attrs);
    gtk_box_pack_start(GTK_BOX(names), name, FALSE, FALSE, 0);
    if (g_app_info_get_description(info))
        gtk_box_pack_start(GTK_BOX(names), wrapped(g_app_info_get_description(info), "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(head), names, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), head, FALSE, FALSE, 0);

    GtkWidget *details = fg_group(body, "Details");
    detail(details, "Type", g_desktop_app_info_get_generic_name(app));
    detail(details, "Categories", g_desktop_app_info_get_categories(app));
    detail(details, "Command", g_app_info_get_commandline(info));
    const char *const *types = g_app_info_get_supported_types(info);
    g_autofree char *opens = types && *types ? g_strdup_printf("%u file types", g_strv_length((char **)types)) : NULL;
    detail(details, "Opens", opens);
    detail(details, "Desktop entry", g_desktop_app_info_get_filename(app));

    /* Profiles. */
    g_autoptr(GKeyFile) file = load();
    g_autoptr(GPtrArray) profiles = profiles_of(file, id);
    g_autofree char *intro = g_strdup_printf("Each profile runs %s as a separate instance with its own sign-ins and "
                                             "settings. With profiles, the dock asks which one to open.",
                                             g_app_info_get_display_name(info));
    GtkWidget *group = fg_group(body, "Profiles");
    fg_row(group, profiles->len ? "Profiles" : "No profiles yet", intro, NULL);
    if (profiles->len)
        fg_row(group, "Window borders",
               "A profile can mark its windows with a thin border in its colour, so you can tell them apart. "
               "Borders show on windows opened from the dock.", NULL);
    for (guint i = 0; i < profiles->len; i++) {
        GtkWidget *remove = gtk_button_new_with_label("Remove");
        g_object_set_data_full(G_OBJECT(remove), "profile", g_strdup(profiles->pdata[i]), g_free);
        g_signal_connect(remove, "clicked", G_CALLBACK(remove_profile), NULL);
        GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_box_pack_start(GTK_BOX(controls), border_picker(file, id, profiles->pdata[i]), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(controls), remove, FALSE, FALSE, 0);
        fg_row(group, profiles->pdata[i], NULL, controls);
    }
    GtkWidget *add_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Name, such as Work");
    atk_object_set_name(gtk_widget_get_accessible(entry), "New profile name");
    GtkWidget *add = gtk_button_new_with_label("Add");
    gtk_box_pack_start(GTK_BOX(add_box), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(add_box), add, FALSE, FALSE, 0);
    GtkWidget *error = wrapped("", "error");
    gtk_widget_set_no_show_all(error, TRUE);
    g_object_set_data(G_OBJECT(entry), "error", error);
    g_signal_connect(entry, "activate", G_CALLBACK(add_profile), entry);
    g_signal_connect(add, "clicked", G_CALLBACK(add_profile), entry);
    fg_row(group, "Add a profile", NULL, add_box);
    gtk_box_pack_start(GTK_BOX(body), error, FALSE, FALSE, 0);

    if (profiles->len) {
        GtkWidget *options = fg_group(body, "Profile data");
        GtkWidget *main = gtk_combo_box_text_new();
        g_object_set_data(G_OBJECT(main), "loading", GINT_TO_POINTER(1));
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(main), "", "None: every profile has its own data");
        for (guint i = 0; i < profiles->len; i++)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(main), profiles->pdata[i], profiles->pdata[i]);
        g_autofree char *saved = g_key_file_get_string(file, id, "Main", NULL);
        if (!saved || !gtk_combo_box_set_active_id(GTK_COMBO_BOX(main), g_strstrip(saved)))
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(main), saved ? "" : profiles->pdata[0]);
        g_object_set_data(G_OBJECT(main), "loading", NULL);
        g_signal_connect(main, "changed", G_CALLBACK(main_changed), NULL);
        g_autofree char *main_title = g_strdup_printf("Uses %s's existing data", g_app_info_get_display_name(info));
        fg_row(options, main_title, NULL, main);
        GtkWidget *isolation = gtk_combo_box_text_new();
        g_object_set_data(G_OBJECT(isolation), "loading", GINT_TO_POINTER(1));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(isolation), "Automatic choice");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(isolation), "A data folder (Chromium and Electron apps)");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(isolation), "Separate config and data folders");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(isolation), "A separate home folder");
        g_autofree char *mode = g_key_file_get_string(file, id, "Isolation", NULL);
        int active = 0;
        for (int i = 0; mode && i < 4; i++)
            if (g_ascii_strcasecmp(g_strstrip(mode), isolation_names[i]) == 0)
                active = i;
        gtk_combo_box_set_active(GTK_COMBO_BOX(isolation), active);
        g_object_set_data(G_OBJECT(isolation), "loading", NULL);
        g_signal_connect(isolation, "changed", G_CALLBACK(isolation_changed), NULL);
        g_autofree char *where = g_build_filename(g_get_user_data_dir(), "stillo", "app-profiles", NULL);
        g_autofree char *note = g_strdup_printf("Other profiles keep their data in %s. Removing a profile keeps its data.", where);
        fg_row(options, "Keep other profiles apart with", note, isolation);
    }
    g_ptr_array_unref(apps);
}
