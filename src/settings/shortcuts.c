#include "settings.h"
#include "stillo.h"
#include "hot-corners.h"

/* Keyboard shortcuts and window snapping preferences. The desktop reads the same keys at run time. */

#define KEYBINDINGS "org.stillo.desktop.keybindings"

static GSettings *keys;

static GSettings *keybinding_settings(void) {
    if (keys)
        return keys;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, KEYBINDINGS, TRUE) : NULL;
    if (schema)
        keys = g_settings_new_full(schema, NULL, NULL);
    return keys;
}

static const struct {
    const char *title;
    int first, last;
} groups[] = {
    {"System", FG_ACT_OVERVIEW, FG_ACT_AGENT_TRANSLATE},
    {"Screenshots", FG_ACT_SCREENSHOT_UI, FG_ACT_SCREEN_RECORD},
    {"Windows", FG_ACT_SWITCH_WINDOWS, FG_ACT_SHOW_DESKTOP_DISPLAY},
    {"Tiling", FG_ACT_TILE_TOP_LEFT, FG_ACT_TILE_RIGHT_TWO_THIRDS},
    {"Workspaces", FG_ACT_WORKSPACE_PREV, FG_ACT_COUNT - 1},
};

static void load_bindings(FgBindings *b) {
    fg_bindings_clear(b);
    GSettings *s = keybinding_settings();
    if (!s)
        return;
    for (int a = 0; a < FG_ACT_COUNT; ++a) {
        g_auto(GStrv) values = g_settings_get_strv(s, fg_action_key(a));
        for (int i = 0; values[i]; ++i) {
            FgAccel accel;
            if (fg_accel_parse(values[i], &accel))
                fg_bindings_add(b, a, accel);
        }
    }
}

static void remove_accel(int action, FgAccel accel) {
    GSettings *s = keybinding_settings();
    g_auto(GStrv) values = g_settings_get_strv(s, fg_action_key(action));
    GPtrArray *kept = g_ptr_array_new();
    for (int i = 0; values[i]; ++i) {
        FgAccel other;
        if (!fg_accel_parse(values[i], &other) || other.sym != accel.sym || other.mods != accel.mods)
            g_ptr_array_add(kept, values[i]);
    }
    g_ptr_array_add(kept, NULL);
    g_settings_set_strv(s, fg_action_key(action), (const char *const *)kept->pdata);
    g_ptr_array_free(kept, TRUE);
}

static unsigned workspace_count(void) {
    g_autoptr(GSettings) desktop = g_settings_new("org.stillo.desktop");
    return (unsigned)g_settings_get_int(desktop, "workspace-count");
}

static bool workspace_action_hidden(int action, unsigned count) {
    if (action >= FG_ACT_WORKSPACE_1 && action < FG_ACT_MOVE_1)
        return (unsigned)(action - FG_ACT_WORKSPACE_1) >= count;
    if (action >= FG_ACT_MOVE_1 && action < FG_ACT_COUNT)
        return (unsigned)(action - FG_ACT_MOVE_1) >= count;
    return false;
}

static bool confirm(const char *text) {
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                            GTK_BUTTONS_NONE, "%s", text);
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Reassign", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(ask), GTK_RESPONSE_CANCEL);
    int response = gtk_dialog_run(GTK_DIALOG(ask));
    gtk_widget_destroy(ask);
    return response == GTK_RESPONSE_ACCEPT;
}

/* ---- Recording a shortcut in place: the key caps themselves listen, as in macOS's Keyboard Shortcuts. ---- */

static struct {
    int action;          /* the action being recorded, or -1 */
    GtkWidget *keys;     /* its key caps button */
    GtkWidget *message;  /* where a refused shortcut is explained */
    gulong key_handler, focus_handler;
} recording = {-1, NULL, NULL, 0, 0};

#define HINT "Click a shortcut, then type the new one."
static void say(const char *text) {
    if (recording.message)
        gtk_label_set_text(GTK_LABEL(recording.message), text ? text : HINT);
}

static void stop_recording(void) {
    if (recording.action < 0)
        return;
    GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
    gdk_seat_ungrab(seat);
    if (fg_settings_window) {
        if (recording.key_handler)
            g_signal_handler_disconnect(fg_settings_window, recording.key_handler);
        if (recording.focus_handler)
            g_signal_handler_disconnect(fg_settings_window, recording.focus_handler);
    }
    recording.key_handler = recording.focus_handler = 0;
    recording.action = -1;
    if (recording.keys)
        g_object_remove_weak_pointer(G_OBJECT(recording.keys), (gpointer *)&recording.keys);
    recording.keys = NULL;
    fg_refresh_later(); /* the key caps show the saved shortcut again */
}

/* Writes the shortcut and ends recording; false when it was refused and recording goes on. */
static bool record(int action, guint keyval, GdkModifierType state) {
    g_autofree char *name = gtk_accelerator_name(keyval, state);
    FgAccel accel;
    if (!fg_accel_parse(name, &accel)) {
        say("That key cannot be used as a shortcut.");
        return false;
    }
    if (!(accel.mods & (FG_MOD_SUPER | FG_MOD_CTRL | FG_MOD_ALT)) && !(keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F35)) {
        say("Include Super, Ctrl or Alt so that typing still works.");
        return false;
    }
    FgBindings b;
    load_bindings(&b);
    int other = fg_bindings_conflict(&b, accel, action);
    if (other == FG_ACT_RESERVED) {
        say("That shortcut is reserved by the desktop.");
        return false;
    }
    if (other >= 0) {
        g_autofree char *label = gtk_accelerator_get_label(keyval, state);
        g_autofree char *text = g_strdup_printf("%s is already used for “%s”. Reassign it to “%s”?", label,
                                                fg_action_title(other), fg_action_title(action));
        GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
        gdk_seat_ungrab(seat); /* the question needs the keyboard */
        if (!confirm(text)) {
            stop_recording();
            return true;
        }
        remove_accel(other, accel);
    }
    /* The new shortcut replaces the first one and keeps any alternatives. */
    g_auto(GStrv) values = g_settings_get_strv(keybinding_settings(), fg_action_key(action));
    GPtrArray *next = g_ptr_array_new();
    g_ptr_array_add(next, name);
    for (int i = 1; values[i - 1] && values[i]; ++i) {
        FgAccel old;
        if (fg_accel_parse(values[i], &old) && (old.sym != accel.sym || old.mods != accel.mods))
            g_ptr_array_add(next, values[i]);
    }
    g_ptr_array_add(next, NULL);
    g_settings_set_strv(keybinding_settings(), fg_action_key(action), (const char *const *)next->pdata);
    g_ptr_array_free(next, TRUE);
    stop_recording();
    return true;
}

static gboolean recording_key(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget;
    (void)data;
    if (recording.action < 0)
        return FALSE;
    GdkModifierType state = event->state & gtk_accelerator_get_default_mod_mask();
    if (event->is_modifier)
        return TRUE;
    if (event->keyval == GDK_KEY_Escape && !state) {
        stop_recording();
        return TRUE;
    }
    if (event->keyval == GDK_KEY_BackSpace && !state) {
        g_settings_set_strv(keybinding_settings(), fg_action_key(recording.action), NULL);
        stop_recording();
        return TRUE;
    }
    guint keyval = event->keyval;
    gdk_keymap_translate_keyboard_state(gdk_keymap_get_for_display(gdk_display_get_default()),
                                        event->hardware_keycode, 0, event->group, &keyval, NULL, NULL, NULL);
    record(recording.action, gdk_keyval_to_lower(keyval), state);
    return TRUE;
}

static gboolean recording_focus(GtkWidget *widget, GdkEvent *event, gpointer data) {
    (void)widget;
    (void)event;
    (void)data;
    stop_recording();
    return FALSE;
}

static void start_recording(GtkButton *button, gpointer data) {
    int action = GPOINTER_TO_INT(data);
    if (recording.action == action) { /* a second click cancels */
        stop_recording();
        return;
    }
    stop_recording();
    recording.action = action;
    recording.keys = GTK_WIDGET(button);
    g_object_add_weak_pointer(G_OBJECT(button), (gpointer *)&recording.keys);
    GtkWidget *old = gtk_bin_get_child(GTK_BIN(button));
    if (old)
        gtk_widget_destroy(old);
    GtkWidget *prompt = gtk_label_new("Type a shortcut…");
    gtk_container_add(GTK_CONTAINER(button), prompt);
    gtk_widget_show(prompt);
    gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(button)), "fg-recording");
    say("Escape cancels. Backspace turns the shortcut off.");
    recording.key_handler = g_signal_connect(fg_settings_window, "key-press-event", G_CALLBACK(recording_key), NULL);
    recording.focus_handler =
        g_signal_connect(fg_settings_window, "focus-out-event", G_CALLBACK(recording_focus), NULL);
    /* Desktop shortcuts would otherwise act before Settings sees the keys. */
    GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
    gdk_seat_grab(seat, gtk_widget_get_window(GTK_WIDGET(fg_settings_window)), GDK_SEAT_CAPABILITY_KEYBOARD, FALSE,
                  NULL, NULL, NULL, NULL);
}

static void reset(GtkButton *button, gpointer data) {
    (void)button;
    int action = GPOINTER_TO_INT(data);
    FgBindings b;
    load_bindings(&b);
    GSettings *s = keybinding_settings();
    g_autoptr(GVariant) def = g_settings_get_default_value(s, fg_action_key(action));
    g_autofree const char **values = g_variant_get_strv(def, NULL);
    for (int i = 0; values[i]; ++i) {
        FgAccel accel;
        if (!fg_accel_parse(values[i], &accel))
            continue;
        int other = fg_bindings_conflict(&b, accel, action);
        if (other >= 0) {
            g_autofree char *text = g_strdup_printf("The default for “%s” is used for “%s”. Reassign it?",
                                                    fg_action_title(action), fg_action_title(other));
            if (!confirm(text))
                return;
            remove_accel(other, accel);
        }
    }
    g_settings_reset(s, fg_action_key(action));
}

static void lock_now(GtkButton *button, gpointer unused) {
    (void)button;
    (void)unused;
    char *args[] = {"stillo-core", "--lock", NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error)) {
        fg_error(error->message);
        g_error_free(error);
    }
}

static void reset_all(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    GSettings *s = keybinding_settings();
    for (int a = 0; a < FG_ACT_COUNT; ++a)
        g_settings_reset(s, fg_action_key(a));
}

/* One key cap for each key of an accelerator: modifiers first, as macOS writes them. */
static void add_caps(GtkWidget *box, const char *accelerator) {
    guint key;
    GdkModifierType mods;
    gtk_accelerator_parse(accelerator, &key, &mods);
    if (!key && g_str_equal(accelerator, "Super_L")) {
        key = GDK_KEY_Super_L;
    }
    const struct {
        GdkModifierType mod;
        const char *name;
    } order[] = {{GDK_CONTROL_MASK, "Ctrl"}, {GDK_MOD1_MASK, "Alt"}, {GDK_SHIFT_MASK, "Shift"}, {GDK_SUPER_MASK, "Super"}};
    for (guint i = 0; i < G_N_ELEMENTS(order); i++) {
        if (!(mods & order[i].mod))
            continue;
        GtkWidget *cap = gtk_label_new(order[i].name);
        gtk_style_context_add_class(gtk_widget_get_style_context(cap), "fg-keycap");
        gtk_box_pack_start(GTK_BOX(box), cap, FALSE, FALSE, 0);
    }
    const char *arrow = key == GDK_KEY_Left ? "←" : key == GDK_KEY_Right ? "→" : key == GDK_KEY_Up ? "↑"
                        : key == GDK_KEY_Down ? "↓" : NULL;
    g_autofree char *label = key == GDK_KEY_Super_L ? g_strdup("Super")
                             : arrow                 ? g_strdup(arrow)
                                                     : gtk_accelerator_get_label(key, 0);
    GtkWidget *cap = gtk_label_new(label);
    gtk_style_context_add_class(gtk_widget_get_style_context(cap), "fg-keycap");
    gtk_box_pack_start(GTK_BOX(box), cap, FALSE, FALSE, 0);
}

static char *spoken_shortcuts(char **values) {
    GString *text = g_string_new(NULL);
    for (int i = 0; values[i]; ++i) {
        guint key;
        GdkModifierType mods;
        gtk_accelerator_parse(values[i], &key, &mods);
        if (!key)
            continue;
        g_autofree char *label = gtk_accelerator_get_label(key, mods);
        g_string_append_printf(text, "%s%s", text->len ? " or " : "", label);
    }
    return g_string_free(text, FALSE);
}

static GtkWidget *key_caps(int action) {
    g_auto(GStrv) values = g_settings_get_strv(keybinding_settings(), fg_action_key(action));
    GtkWidget *button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-keys");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    int shown = 0;
    for (int i = 0; values[i]; ++i) {
        guint key;
        GdkModifierType mods;
        gtk_accelerator_parse(values[i], &key, &mods);
        if (!key)
            continue;
        if (shown++) {
            GtkWidget *or = gtk_label_new("or");
            gtk_style_context_add_class(gtk_widget_get_style_context(or), "fg-keys-or");
            gtk_widget_set_margin_start(or, 4);
            gtk_widget_set_margin_end(or, 4);
            gtk_box_pack_start(GTK_BOX(box), or, FALSE, FALSE, 0);
        }
        add_caps(box, values[i]);
    }
    if (!shown) {
        GtkWidget *off = gtk_label_new("Set shortcut");
        gtk_style_context_add_class(gtk_widget_get_style_context(off), "fg-keys-off");
        gtk_box_pack_start(GTK_BOX(box), off, FALSE, FALSE, 0);
    }
    gtk_container_add(GTK_CONTAINER(button), box);
    g_autofree char *keys = spoken_shortcuts(values);
    g_autofree char *spoken = g_strdup_printf("Change shortcut for %s%s%s", fg_action_title(action),
                                              *keys ? ", now " : ", now off", keys);
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    gtk_widget_set_tooltip_text(button, "Click, then type the new shortcut");
    g_signal_connect(button, "clicked", G_CALLBACK(start_recording), GINT_TO_POINTER(action));
    return button;
}

static void bindings_changed(GSettings *s, const char *key, gpointer data) {
    (void)s;
    (void)key;
    (void)data;
    if (fg_settings_page == KEYBOARD && recording.action < 0)
        fg_refresh_later();
}

/* ---- The page: categories, each a subpage of its shortcuts. ---- */

static const struct {
    const char *id, *icon, *tint, *detail;
} kinds[] = {
    {"system", "computer-symbolic", "gray", "Overview, terminal and screen lock"},
    {"screenshots", "camera-photo-symbolic", "pink", "Capture bar, screen, window and screen recording"},
    {"windows", "focus-windows-symbolic", "blue", "Switch, close, minimize, snap and show the desktop"},
    {"tiling", "view-grid-symbolic", "indigo", "Quarters and thirds of the screen"},
    {"workspaces", "view-paged-symbolic", "teal", "Switch workspaces and move windows between them"},
};
G_STATIC_ASSERT(G_N_ELEMENTS(kinds) == G_N_ELEMENTS(groups));

static int shown_group = -1; /* the category whose shortcuts are shown, or -1 for the list */

static void back_to_categories(void) {
    stop_recording();
    shown_group = -1;
}

static void open_group(const char *id) {
    for (guint g = 0; g < G_N_ELEMENTS(kinds); g++)
        if (g_str_equal(kinds[g].id, id))
            shown_group = (int)g;
}

static void group_clicked(GtkButton *button, gpointer data) {
    (void)button;
    shown_group = GPOINTER_TO_INT(data);
    fg_rebuild();
}

static void shortcut_rows(GtkWidget *card, guint g, unsigned workspaces) {
    GSettings *s = keybinding_settings();
    if (g == 0) {
        GtkWidget *fixed = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
        add_caps(fixed, "Super_L");
        gtk_widget_set_margin_end(fixed, 6);
        fg_row(card, "Open overview", "Tap Super on its own. This cannot be changed.", fixed);
        static const char *const tap[] = {"Super_L", NULL};
        fg_index_keys(tap);
    }
    for (int a = groups[g].first; a <= groups[g].last; ++a) {
        if (workspace_action_hidden(a, workspaces))
            continue;
        GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        g_autoptr(GVariant) custom = g_settings_get_user_value(s, fg_action_key(a));
        if (custom) {
            GtkWidget *undo = gtk_button_new_from_icon_name("edit-undo-symbolic", GTK_ICON_SIZE_MENU);
            gtk_button_set_relief(GTK_BUTTON(undo), GTK_RELIEF_NONE);
            g_autofree char *undo_name = g_strdup_printf("Restore default shortcut for %s", fg_action_title(a));
            gtk_widget_set_tooltip_text(undo, "Restore the default");
            atk_object_set_name(gtk_widget_get_accessible(undo), undo_name);
            g_signal_connect(undo, "clicked", G_CALLBACK(reset), GINT_TO_POINTER(a));
            gtk_box_pack_start(GTK_BOX(controls), undo, FALSE, FALSE, 0);
        }
        gtk_box_pack_start(GTK_BOX(controls), key_caps(a), FALSE, FALSE, 0);
        fg_row(card, fg_action_title(a), NULL, controls);
        if (fg_indexing()) {
            g_auto(GStrv) values = g_settings_get_strv(s, fg_action_key(a));
            fg_index_keys((const char *const *)values);
        }
    }
}

static unsigned changed_in(guint g) {
    unsigned n = 0;
    for (int a = groups[g].first; a <= groups[g].last; ++a) {
        g_autoptr(GVariant) custom = g_settings_get_user_value(keybinding_settings(), fg_action_key(a));
        n += custom != NULL;
    }
    return n;
}


/* Swap Command and Option: an XKB option in GNOME's input-sources setting, which the Wayland compositor builds
 * its keymap from and the Xorg window manager hands to the X server. On a PC keyboard it swaps Alt and Super. */
#define SWAP_ALT_WIN "altwin:swap_alt_win"

static GSettings *input_sources(void) {
    static GSettings *settings;
    if (settings) return settings;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.input-sources", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "xkb-options")) settings = g_settings_new_full(schema, NULL, NULL);
    return settings;
}

static gboolean swap_get(GValue *value, GVariant *variant, gpointer data) {
    (void)data;
    g_autofree const char **options = g_variant_get_strv(variant, NULL);
    g_value_set_boolean(value, g_strv_contains(options, SWAP_ALT_WIN));
    return TRUE;
}

static GVariant *swap_set(const GValue *value, const GVariantType *type, gpointer data) {
    (void)type;
    g_auto(GStrv) current = g_settings_get_strv(data, "xkb-options");
    g_autoptr(GStrvBuilder) next = g_strv_builder_new();
    for (char **o = current; *o; ++o)
        if (strcmp(*o, SWAP_ALT_WIN) != 0 && !g_str_has_prefix(*o, "altwin:swap_")) g_strv_builder_add(next, *o);
    if (g_value_get_boolean(value)) g_strv_builder_add(next, SWAP_ALT_WIN);
    g_auto(GStrv) list = g_strv_builder_end(next);
    return g_variant_new_strv((const char *const *)list, -1);
}

static bool apple_keyboard(void) {
    g_autofree char *vendor = NULL, *devices = NULL;
    if (g_file_get_contents("/sys/class/dmi/id/sys_vendor", &vendor, NULL, NULL) && g_str_has_prefix(vendor, "Apple"))
        return true;
    return g_file_get_contents("/proc/bus/input/devices", &devices, NULL, NULL) && strstr(devices, "Vendor=05ac");
}


/* Fn and the F-keys are not keys XKB sees: the kernel's hid_apple driver handles them. Its options are changed
 * through a small root helper under pkexec, which also keeps them for the next boot. */
#define APPLE_PARAMS "/sys/module/hid_apple/parameters/"
#define APPLE_HELPER STILLO_LIBEXEC "/stillo-apple-keyboard"

static int apple_param(const char *name) {
    g_autofree char *path = g_strconcat(APPLE_PARAMS, name, NULL), *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return -1;
    return atoi(text);
}

static bool apple_fn_on(const char *name) {
    int v = apple_param(name);
    return g_str_equal(name, "fnmode") ? v == 2 : v == 1;
}

static void apple_sync(GtkSwitch *sw) {
    const char *name = g_object_get_data(G_OBJECT(sw), "apple-param");
    gtk_switch_set_state(sw, apple_fn_on(name));
    gtk_switch_set_active(sw, apple_fn_on(name));
}

static void apple_done(GObject *source, GAsyncResult *result, gpointer data) {
    GtkSwitch *sw = data;
    g_autoptr(GError) error = NULL;
    g_autofree char *err = NULL;
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, NULL, &err, &error);
    int status = g_subprocess_get_if_exited(G_SUBPROCESS(source)) ? g_subprocess_get_exit_status(G_SUBPROCESS(source)) : 1;
    /* 126 and 127: the password prompt was dismissed or not allowed; the switch just goes back. */
    if (status != 0 && status != 126 && status != 127) fg_error(err && *err ? g_strstrip(err) : "The setting could not be changed");
    if (!gtk_widget_in_destruction(GTK_WIDGET(sw))) {
        g_object_set_data(G_OBJECT(sw), "apple-busy", NULL);
        apple_sync(sw);
    }
    g_object_unref(sw);
}

static gboolean apple_state_set(GtkSwitch *sw, gboolean on, gpointer data) {
    (void)data;
    if (g_object_get_data(G_OBJECT(sw), "apple-busy")) return TRUE;
    const char *name = g_object_get_data(G_OBJECT(sw), "apple-param");
    if (on == apple_fn_on(name)) return FALSE;
    const char *value = g_str_equal(name, "fnmode") ? (on ? "2" : "3") : (on ? "1" : "0");
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error,
                                                "pkexec", APPLE_HELPER, "set", name, value, NULL);
    if (!p) {
        fg_error(error->message);
        return TRUE;
    }
    g_object_set_data(G_OBJECT(sw), "apple-busy", GINT_TO_POINTER(1));
    g_subprocess_communicate_utf8_async(p, NULL, NULL, apple_done, g_object_ref(sw));
    return TRUE; /* the state follows once the helper is done */
}

static void apple_row(GtkWidget *card, const char *param, const char *title, const char *detail) {
    if (apple_param(param) < 0) return;
    GtkWidget *sw = gtk_switch_new();
    g_object_set_data(G_OBJECT(sw), "apple-param", (gpointer)param);
    apple_sync(GTK_SWITCH(sw));
    g_signal_connect(sw, "state-set", G_CALLBACK(apple_state_set), NULL);
    atk_object_set_name(gtk_widget_get_accessible(sw), title);
    fg_row(card, title, detail, sw);
}

static void modifier_keys(GtkWidget *body) {
    GSettings *sources = input_sources();
    if (!sources) return;
    GtkWidget *card = fg_group(body, "Modifier keys");
    GtkWidget *swap = gtk_switch_new();
    g_settings_bind_with_mapping(sources, "xkb-options", swap, "active", G_SETTINGS_BIND_DEFAULT, swap_get, swap_set,
                                 sources, NULL);
    atk_object_set_name(gtk_widget_get_accessible(swap), "Swap Command and Option");
    fg_row(card, apple_keyboard() ? "Swap Command and Option" : "Swap Alt and Super",
           "Command (⌘) is Super: tap it for the overview. Swapped, Option is Super and Command is Alt, as on a "
           "PC keyboard.",
           swap);
    apple_row(card, "swap_fn_leftctrl", "Swap Fn and Control",
              "Control moves to the bottom-left corner, where it is on a PC keyboard, and Fn takes its place.");
    apple_row(card, "fnmode", "Use F1, F2, etc. as standard function keys",
              "Hold Fn for brightness, volume and the other printed features.");
}

void fg_shortcuts_page(GtkWidget *body) {
    GSettings *s = keybinding_settings();
    fg_subpages(KEYBOARD, open_group);
    if (!s) {
        fg_row(fg_group(body, "Shortcuts"), "Shortcut preferences are unavailable", NULL, NULL);
        return;
    }
    static gulong watching;
    if (!watching)
        watching = g_signal_connect(s, "changed", G_CALLBACK(bindings_changed), NULL);
    unsigned workspaces = workspace_count();
    if (fg_indexing()) { /* every shortcut is found by the settings search, in its category */
        GtkWidget *card = fg_group(body, "Shortcuts");
        for (guint g = 0; g < G_N_ELEMENTS(groups); ++g)
            fg_icon_row(card, NULL, groups[g].title, kinds[g].detail, NULL, TRUE);
        for (guint g = 0; g < G_N_ELEMENTS(groups); ++g) {
            fg_index_sub(kinds[g].id);
            shortcut_rows(fg_group(body, groups[g].title), g, workspaces);
        }
        fg_index_sub(NULL);
        modifier_keys(body);
        fg_app_shortcuts_section(body);
        return;
    }
    if (shown_group >= 0) {
        guint g = (guint)shown_group;
        fg_detail_header(groups[g].title, back_to_categories);
        GtkWidget *card = fg_group(body, "Shortcuts");
        recording.message = gtk_label_new(HINT);
        gtk_label_set_xalign(GTK_LABEL(recording.message), 0);
        gtk_label_set_line_wrap(GTK_LABEL(recording.message), TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(recording.message), "fg-group-hint");
        g_object_add_weak_pointer(G_OBJECT(recording.message), (gpointer *)&recording.message);
        gtk_box_pack_start(GTK_BOX(gtk_widget_get_parent(card)), recording.message, FALSE, FALSE, 0);
        gtk_box_reorder_child(GTK_BOX(gtk_widget_get_parent(card)), recording.message, 1);
        shortcut_rows(card, g, workspaces);
        return;
    }
    GtkWidget *card = fg_group(body, "Shortcuts");
    for (guint g = 0; g < G_N_ELEMENTS(groups); ++g) {
        unsigned changed = changed_in(g);
        g_autofree char *detail = changed ? g_strdup_printf("%s · %u changed", kinds[g].detail, changed)
                                          : g_strdup(kinds[g].detail);
        GtkWidget *row = fg_icon_row(card, fg_tile(kinds[g].icon, kinds[g].tint), groups[g].title, detail,
                                     fg_chevron(), TRUE);
        g_signal_connect(row, "clicked", G_CALLBACK(group_clicked), GINT_TO_POINTER(g));
    }
    modifier_keys(body);
    fg_app_shortcuts_section(body);
    GtkWidget *all = gtk_button_new_with_label("Restore Defaults");
    g_signal_connect(all, "clicked", G_CALLBACK(reset_all), NULL);
    fg_row(card = fg_group(body, "Defaults"), "Restore every desktop shortcut", NULL, all);
    GtkWidget *lock = gtk_button_new_with_label("Lock now");
    g_signal_connect(lock, "clicked", G_CALLBACK(lock_now), NULL);
    fg_row(fg_group(body, "Session"), "Screen lock", NULL, lock);
}

static const char *const zone_titles[FG_ZONE_COUNT] = {
    "Nothing", "Left half", "Right half", "Maximize", "Top half", "Bottom half",
    "Top-left quarter", "Top-right quarter", "Bottom-left quarter", "Bottom-right quarter",
    "Left third", "Center third", "Right third", "Left two thirds", "Right two thirds"};
static const char *const hotspot_titles[FG_HOT_COUNT] = {
    "Left edge", "Right edge", "Top edge", "Bottom edge",
    "Top-left corner", "Top-right corner", "Bottom-left corner", "Bottom-right corner"};

/* Where each zone lies on the screen, as fractions: x, y, width, height. */
static const double zone_rects[FG_ZONE_COUNT][4] = {
    {0, 0, 0, 0},         {0, 0, .5, 1},       {.5, 0, .5, 1},     {0, 0, 1, 1},       {0, 0, 1, .5},
    {0, .5, 1, .5},       {0, 0, .5, .5},      {.5, 0, .5, .5},    {0, .5, .5, .5},    {.5, .5, .5, .5},
    {0, 0, 1.0 / 3, 1},   {1.0 / 3, 0, 1.0 / 3, 1}, {2.0 / 3, 0, 1.0 / 3, 1}, {0, 0, 2.0 / 3, 1}, {1.0 / 3, 0, 2.0 / 3, 1}};

typedef struct {
    GSettings *desktop;
    GtkWidget *preview;
    int shown; /* the zone drawn in the preview, or -1 */
} Diagram;

static int zone_index(const char *nick) {
    for (int z = 0; z < FG_ZONE_COUNT; ++z)
        if (g_strcmp0(fg_zone_nicks[z], nick) == 0)
            return z;
    return 0;
}

static gboolean draw_preview(GtkWidget *area, cairo_t *cr, gpointer data) {
    Diagram *d = data;
    if (d->shown <= 0)
        return FALSE;
    double w = gtk_widget_get_allocated_width(area), h = gtk_widget_get_allocated_height(area);
    const double *r = zone_rects[d->shown];
    double pad = 3;
    cairo_set_source_rgba(cr, 1, 1, 1, 0.22);
    cairo_rectangle(cr, r[0] * w + pad, r[1] * h + pad, r[2] * w - 2 * pad, r[3] * h - 2 * pad);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.75);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return FALSE;
}

static void show_zone(Diagram *d, int zone) {
    d->shown = zone;
    gtk_widget_queue_draw(d->preview);
}

static void spot_label(GtkWidget *button, int zone, int hotspot) {
    gtk_button_set_label(GTK_BUTTON(button), zone_titles[zone]);
    GtkStyleContext *style = gtk_widget_get_style_context(button);
    if (zone == 0)
        gtk_style_context_add_class(style, "fg-zone-off");
    else
        gtk_style_context_remove_class(style, "fg-zone-off");
    g_autofree char *spoken = g_strdup_printf("%s: %s", hotspot_titles[hotspot], zone_titles[zone]);
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    g_autofree char *tip = g_strdup_printf("Dragging a window to the %s: %s", hotspot_titles[hotspot], zone_titles[zone]);
    gtk_widget_set_tooltip_text(button, tip);
}

static void zone_picked(GtkMenuItem *item, gpointer data) {
    if (!gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item)))
        return;
    GtkWidget *button = data;
    Diagram *d = g_object_get_data(G_OBJECT(button), "diagram");
    int hotspot = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "hotspot"));
    int zone = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "zone"));
    g_settings_set_string(d->desktop, fg_hotspot_keys[hotspot], fg_zone_nicks[zone]);
    spot_label(button, zone, hotspot);
    show_zone(d, zone);
}

static void spot_clicked(GtkButton *button, gpointer data) {
    Diagram *d = data;
    int hotspot = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "hotspot"));
    g_autofree char *current = g_settings_get_string(d->desktop, fg_hotspot_keys[hotspot]);
    GtkWidget *menu = gtk_menu_new();
    GSList *group = NULL;
    for (int z = 0; z < FG_ZONE_COUNT; ++z) {
        if (z == 1 || z == 3 || z == 6 || z == 10) /* halves, whole screen, quarters, thirds */
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        GtkWidget *item = gtk_radio_menu_item_new_with_label(group, zone_titles[z]);
        group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), z == zone_index(current));
        g_object_set_data(G_OBJECT(item), "zone", GINT_TO_POINTER(z));
        g_signal_connect(item, "toggled", G_CALLBACK(zone_picked), button);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(button), NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(button), GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST, NULL);
}

static gboolean spot_hovered(GtkWidget *button, GdkEvent *event, gpointer data) {
    (void)event;
    Diagram *d = data;
    int hotspot = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "hotspot"));
    g_autofree char *current = g_settings_get_string(d->desktop, fg_hotspot_keys[hotspot]);
    show_zone(d, zone_index(current));
    return FALSE;
}

static gboolean spot_left(GtkWidget *button, GdkEvent *event, gpointer data) {
    (void)button;
    (void)event;
    show_zone(data, -1);
    return FALSE;
}

/* A screen whose edges and corners each name the zone a window dragged there fills; pointing at one draws
 * the zone, and clicking it picks another. */
static GtkWidget *zone_diagram(GSettings *desktop) {
    Diagram *d = g_new0(Diagram, 1);
    d->desktop = desktop;
    d->shown = -1;
    GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(frame), "fg-screen");
    gtk_widget_set_size_request(frame, -1, 290);
    g_object_set_data_full(G_OBJECT(frame), "diagram", d, g_free);
    GtkWidget *screen = gtk_overlay_new();
    gtk_box_pack_start(GTK_BOX(frame), screen, TRUE, TRUE, 0);
    d->preview = gtk_drawing_area_new();
    g_signal_connect(d->preview, "draw", G_CALLBACK(draw_preview), d);
    gtk_container_add(GTK_CONTAINER(screen), d->preview);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_homogeneous(GTK_GRID(grid), TRUE);
    gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 10);
    gtk_overlay_add_overlay(GTK_OVERLAY(screen), grid);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(screen), grid, TRUE);
    static const struct {
        int hotspot, column, row;
        GtkAlign h, v;
    } spots[] = {{4, 0, 0, GTK_ALIGN_START, GTK_ALIGN_START}, {2, 1, 0, GTK_ALIGN_CENTER, GTK_ALIGN_START},
                 {5, 2, 0, GTK_ALIGN_END, GTK_ALIGN_START},   {0, 0, 1, GTK_ALIGN_START, GTK_ALIGN_CENTER},
                 {1, 2, 1, GTK_ALIGN_END, GTK_ALIGN_CENTER},  {6, 0, 2, GTK_ALIGN_START, GTK_ALIGN_END},
                 {3, 1, 2, GTK_ALIGN_CENTER, GTK_ALIGN_END},  {7, 2, 2, GTK_ALIGN_END, GTK_ALIGN_END}};
    for (guint i = 0; i < G_N_ELEMENTS(spots); i++) {
        int h = spots[i].hotspot;
        g_autofree char *current = g_settings_get_string(desktop, fg_hotspot_keys[h]);
        GtkWidget *button = gtk_button_new_with_label("");
        g_object_set_data(G_OBJECT(button), "hotspot", GINT_TO_POINTER(h));
        g_object_set_data(G_OBJECT(button), "diagram", d);
        spot_label(button, zone_index(current), h);
        gtk_widget_set_halign(button, spots[i].h);
        gtk_widget_set_valign(button, spots[i].v);
        g_signal_connect(button, "clicked", G_CALLBACK(spot_clicked), d);
        g_signal_connect(button, "enter-notify-event", G_CALLBACK(spot_hovered), d);
        g_signal_connect(button, "focus-in-event", G_CALLBACK(spot_hovered), d);
        g_signal_connect(button, "leave-notify-event", G_CALLBACK(spot_left), d);
        gtk_grid_attach(GTK_GRID(grid), button, spots[i].column, spots[i].row, 1, 1);
    }
    GtkWidget *hint = gtk_label_new("Drag a window to an edge or corner");
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-group-hint");
    gtk_widget_set_opacity(hint, 0.8);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 18);
    gtk_label_set_justify(GTK_LABEL(hint), GTK_JUSTIFY_CENTER);
    gtk_grid_attach(GTK_GRID(grid), hint, 1, 1, 1, 1);
    return frame;
}

/* ---- Hot corners ---- */

/* What a corner can do, in the menu's order; a gap starts a new group. The names are the shortcuts' own keys. */
static const struct {
    const char *value, *title;
    gboolean gap;
} corner_choices[] = {
    {"none", "Nothing", FALSE},
    {"show-desktop", "Show desktop", TRUE},
    {"show-desktop-display", "Show desktop here", FALSE},
    {"toggle-overview", "Overview", FALSE},
    {"workspace-previous", "Previous workspace", TRUE},
    {"workspace-next", "Next workspace", FALSE},
    {"screenshot-ui", "Screenshot bar", TRUE},
    {"terminal", "Terminal", FALSE},
    {"lock-screen", "Lock screen", FALSE},
};
static const char *const corner_titles[FG_CORNER_COUNT] = {"Top-left corner", "Top-right corner",
                                                           "Bottom-left corner", "Bottom-right corner"};

static guint corner_choice(const char *value) {
    for (guint i = 0; i < G_N_ELEMENTS(corner_choices); ++i)
        if (g_strcmp0(corner_choices[i].value, value) == 0)
            return i;
    return 0;
}

static void corner_label(GSettings *desktop, const char *key, gpointer button) {
    int corner = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "corner"));
    g_autofree char *value = g_settings_get_string(desktop, key);
    guint choice = corner_choice(value);
    gtk_button_set_label(GTK_BUTTON(button), corner_choices[choice].title);
    GtkStyleContext *style = gtk_widget_get_style_context(button);
    if (choice == 0)
        gtk_style_context_add_class(style, "fg-zone-off");
    else
        gtk_style_context_remove_class(style, "fg-zone-off");
    g_autofree char *spoken = g_strdup_printf("%s: %s", corner_titles[corner], corner_choices[choice].title);
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    gtk_widget_set_tooltip_text(button, spoken);
}

static void corner_picked(GtkMenuItem *item, gpointer desktop) {
    if (!gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item)))
        return;
    int corner = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "corner"));
    guint choice = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(item), "choice"));
    g_settings_set_string(desktop, fg_corner_keys[corner], corner_choices[choice].value);
}

static void corner_clicked(GtkButton *button, gpointer desktop) {
    int corner = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "corner"));
    g_autofree char *current = g_settings_get_string(desktop, fg_corner_keys[corner]);
    GtkWidget *menu = gtk_menu_new();
    GSList *group = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(corner_choices); ++i) {
        if (corner_choices[i].gap)
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
        GtkWidget *item = gtk_radio_menu_item_new_with_label(group, corner_choices[i].title);
        group = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(item));
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), i == corner_choice(current));
        g_object_set_data(G_OBJECT(item), "corner", GINT_TO_POINTER(corner));
        g_object_set_data(G_OBJECT(item), "choice", GUINT_TO_POINTER(i));
        g_signal_connect(item, "toggled", G_CALLBACK(corner_picked), desktop);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    }
    gtk_widget_show_all(menu);
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(button), NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(button), GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST, NULL);
}

static void corner_delay_picked(GtkComboBox *box, gpointer desktop) {
    const char *id = gtk_combo_box_get_active_id(box);
    if (id)
        g_settings_set_int(desktop, "hot-corner-delay", atoi(id));
}

static void corners_section(GtkWidget *body, GSettings *desktop) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (!g_settings_schema_has_key(schema, fg_corner_keys[0]))
        return;
    GtkWidget *card = fg_group(body, "Hot corners");
    if (fg_indexing())
        for (int c = 0; c < FG_CORNER_COUNT; ++c)
            fg_row(card, corner_titles[c], "Hot corner", NULL);
    GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(frame), "fg-screen");
    gtk_widget_set_size_request(frame, -1, 200);
    g_object_set_data_full(G_OBJECT(frame), "fg-title", g_strdup("Hot corners"), g_free);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_homogeneous(GTK_GRID(grid), TRUE);
    gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 10);
    gtk_box_pack_start(GTK_BOX(frame), grid, TRUE, TRUE, 0);
    for (int c = 0; c < FG_CORNER_COUNT; ++c) {
        gboolean right = c == FG_CORNER_TOP_RIGHT || c == FG_CORNER_BOTTOM_RIGHT;
        gboolean bottom = c == FG_CORNER_BOTTOM_LEFT || c == FG_CORNER_BOTTOM_RIGHT;
        GtkWidget *button = gtk_button_new_with_label("");
        g_object_set_data(G_OBJECT(button), "corner", GINT_TO_POINTER(c));
        gtk_widget_set_halign(button, right ? GTK_ALIGN_END : GTK_ALIGN_START);
        gtk_widget_set_valign(button, bottom ? GTK_ALIGN_END : GTK_ALIGN_START);
        gtk_widget_set_hexpand(button, TRUE);
        gtk_widget_set_vexpand(button, TRUE);
        g_signal_connect(button, "clicked", G_CALLBACK(corner_clicked), desktop);
        g_autofree char *changed = g_strconcat("changed::", fg_corner_keys[c], NULL);
        g_signal_connect_object(desktop, changed, G_CALLBACK(corner_label), button, 0);
        corner_label(desktop, fg_corner_keys[c], button);
        gtk_grid_attach(GTK_GRID(grid), button, right, bottom, 1, 1);
    }
    fg_card_add(card, frame);
    GtkWidget *delay = gtk_combo_box_text_new();
    static const struct { int ms; const char *title; } waits[] = {{0, "At once"}, {150, "After a moment"},
                                                                  {500, "After half a second"}};
    int current = g_settings_get_int(desktop, "hot-corner-delay");
    for (guint i = 0; i < G_N_ELEMENTS(waits); ++i) {
        g_autofree char *id = g_strdup_printf("%d", waits[i].ms);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(delay), id, waits[i].title);
        if (current >= waits[i].ms)
            gtk_combo_box_set_active(GTK_COMBO_BOX(delay), (int)i);
    }
    g_signal_connect(delay, "changed", G_CALLBACK(corner_delay_picked), desktop);
    fg_row(card, "Act when the pointer rests there",
           "Corners do nothing over a fullscreen window, or where another display continues.", delay);
}

static char *pixel_text(GtkScale *scale, double value, gpointer data) {
    (void)scale;
    (void)data;
    return g_strdup_printf("%.0f px", value);
}

static GtkWidget *pixel_slider(GSettings *desktop, const char *key, double low, double high, const char *name) {
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, low, high, 1);
    gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_RIGHT);
    gtk_widget_set_size_request(scale, 260, -1);
    g_signal_connect(scale, "format-value", G_CALLBACK(pixel_text), NULL);
    g_settings_bind(desktop, key, gtk_range_get_adjustment(GTK_RANGE(scale)), "value", G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(scale), name);
    return scale;
}

void fg_multitasking_page(GtkWidget *body, GSettings *desktop) {
    fg_switcher_section(body);
    if (desktop) fg_overview_section(body, desktop);
    GtkWidget *card = fg_group(body, "Workspaces");
    if (!desktop) {
        fg_row(card, "Desktop preferences unavailable", NULL, NULL);
        return;
    }
    GtkWidget *count = gtk_spin_button_new_with_range(1, FG_WORKSPACES_MAX, 1);
    g_settings_bind(desktop, "workspace-count", count, "value", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Number of workspaces", "Windows on a removed workspace move to the last one.", count);
    corners_section(body, desktop);
    card = fg_group(body, "Snap zones");
    GtkWidget *diagram = zone_diagram(desktop);
    g_object_set_data_full(G_OBJECT(diagram), "fg-title", g_strdup("Snap zones"), g_free);
    fg_card_add(card, diagram);
    if (fg_indexing()) /* each edge and corner is found by its name */
        for (int h = 0; h < FG_HOT_COUNT; ++h)
            fg_row(card, hotspot_titles[h], "Snap zone", NULL);
    GtkWidget *region = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(region), "off", "Off");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(region), "upper-corners", "Top corners only");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(region), "side-edges", "Edges and corners");
    g_settings_bind(desktop, "snap-region", region, "active-id", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Snap when dragged to", "Release a window in an active area to place it in that area's zone.", region);
    GtkWidget *preview = gtk_switch_new();
    g_settings_bind(desktop, "snap-preview", preview, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Show where the window will go", NULL, preview);
    card = fg_group(body, "Snap areas");
    fg_row(card, "Target size", "How close to the edge a window snaps.",
           pixel_slider(desktop, "snap-distance", 4, 96, "Target size"));
    fg_row(card, "Target size between displays",
           "A narrower area where two displays meet lets windows cross without snapping.",
           pixel_slider(desktop, "snap-seam-distance", 1, 96, "Target size between displays"));
}
