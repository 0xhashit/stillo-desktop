/* Login Screen: how Stillo's login screen (stillo-greeter, run by greetd) looks and behaves. The settings live
 * in /etc/stillo/greeter.conf, which everyone can read and only root can write: every change goes through
 * stillo-greeter-config under pkexec, which asks for an administrator's password and checks each value.
 * Pictures are decoded here, as the user, and handed over as a plain PNG on stdin. */
#include "settings.h"
#include "display.h"
#include <string.h>

#ifndef STILLO_LIBEXEC
#define STILLO_LIBEXEC "/usr/lib/stillo"
#endif
#define HELPER STILLO_LIBEXEC "/stillo-greeter-config"
#define CONFIG "/etc/stillo/greeter.conf"
#define GROUP "Greeter"

static GKeyFile *config;
static gboolean loading;

static void reload(void) {
    if (!config) config = g_key_file_new();
    g_key_file_load_from_file(config, CONFIG, G_KEY_FILE_NONE, NULL);
}

static char *value(const char *key, const char *fallback) {
    char *v = g_key_file_get_string(config, GROUP, key, NULL);
    if (!v) return g_strdup(fallback);
    return v;
}

static gboolean flag(const char *key, gboolean fallback) {
    g_autofree char *v = value(key, NULL);
    return v ? g_str_equal(v, "true") : fallback;
}

typedef struct {
    GBytes *input;
} Call;

static void helper_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autofree char *err = NULL;
    GSubprocess *process = G_SUBPROCESS(source);
    if (!g_subprocess_communicate_utf8_finish(process, result, NULL, &err, &error) || !g_subprocess_get_successful(process)) {
        int status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
        /* 126 and 127: pkexec was dismissed or not authorized; say nothing more than that. */
        if (status == 126 || status == 127) fg_error("The login screen was not changed: an administrator's password is needed.");
        else fg_error(err && *err ? g_strstrip(err) : (error ? error->message : "The login screen could not be changed."));
        reload();
        fg_refresh_later();
        return;
    }
    reload();
    if (fg_settings_page == USERS) fg_refresh_later(); /* automatic login changed from Settings > Users */
}

/* Run the helper through pkexec with argv, optionally feeding stdin. */
static void helper(const char *const *args, GBytes *input) {
    if (!g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE)) {
        fg_error("The login screen package is not installed (stillo-greeter-config is missing).");
        return;
    }
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, "pkexec");
    g_ptr_array_add(argv, HELPER);
    for (int i = 0; args[i]; i++) g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);
    g_autoptr(GError) error = NULL;
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDERR_PIPE | (input ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0);
    g_autoptr(GSubprocess) process = g_subprocess_newv((const char *const *)argv->pdata, flags, &error);
    g_ptr_array_unref(argv);
    if (!process) { fg_error(error->message); return; }
    if (input) g_subprocess_communicate_async(process, input, NULL, helper_done, NULL);
    else g_subprocess_communicate_utf8_async(process, NULL, NULL, helper_done, NULL);
}

static void set(const char *key, const char *v) {
    if (loading || fg_indexing()) return;
    const char *args[] = {"set", key, v, NULL};
    helper(args, NULL);
}

/* ---- controls ---- */

static void switch_changed(GtkSwitch *toggle, GParamSpec *spec, gpointer key) {
    (void)spec;
    set(key, gtk_switch_get_active(toggle) ? "true" : "false");
}

static void bool_row(GtkWidget *group, const char *key, gboolean fallback, const char *title, const char *detail) {
    GtkWidget *toggle = gtk_switch_new();
    gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
    gtk_switch_set_active(GTK_SWITCH(toggle), flag(key, fallback));
    g_signal_connect(toggle, "notify::active", G_CALLBACK(switch_changed), (gpointer)key);
    fg_row(group, title, detail, toggle);
}

static void combo_changed(GtkComboBox *combo, gpointer key) {
    const char *id = gtk_combo_box_get_active_id(combo);
    if (id) set(key, id);
}

/* choices: id, label, id, label, ..., NULL */
static void choice_row(GtkWidget *group, const char *key, const char *fallback, const char *title, const char *detail,
                       const char *const *choices) {
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_widget_set_valign(combo, GTK_ALIGN_CENTER);
    for (int i = 0; choices[i] && choices[i + 1]; i += 2)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), choices[i], choices[i + 1]);
    g_autofree char *current = value(key, fallback);
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current))
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), fallback);
    g_signal_connect(combo, "changed", G_CALLBACK(combo_changed), (gpointer)key);
    fg_row(group, title, detail, combo);
}

static void text_activated(GtkEntry *entry, gpointer key) {
    /* Settings takes "us, de(nodeadkeys)" or "us;de"; the file keeps a ;-list. */
    g_autofree char *text = g_strdup(gtk_entry_get_text(entry));
    g_strdelimit(text, ", ", ';');
    g_auto(GStrv) parts = g_strsplit(text, ";", -1);
    GPtrArray *kept = g_ptr_array_new();
    for (int i = 0; parts[i]; i++) if (*parts[i]) g_ptr_array_add(kept, parts[i]);
    g_ptr_array_add(kept, NULL);
    g_autofree char *joined = g_strjoinv(";", (char **)kept->pdata);
    g_ptr_array_unref(kept);
    set(key, joined);
}

static void list_row(GtkWidget *group, const char *key, const char *title, const char *detail, const char *placeholder) {
    GtkWidget *entry = gtk_entry_new();
    gtk_widget_set_valign(entry, GTK_ALIGN_CENTER);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 22);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    g_auto(GStrv) list = g_key_file_get_string_list(config, GROUP, key, NULL, NULL);
    g_autofree char *shown = list ? g_strjoinv(", ", list) : g_strdup("");
    gtk_entry_set_text(GTK_ENTRY(entry), shown);
    gtk_widget_set_tooltip_text(entry, "Press Enter to apply");
    g_signal_connect(entry, "activate", G_CALLBACK(text_activated), (gpointer)key);
    fg_row(group, title, detail, entry);
}

/* ---- pictures ---- */

static void picture_chosen(GtkNativeDialog *dialog, int response, gpointer which) {
    if (response != GTK_RESPONSE_ACCEPT) { g_object_unref(dialog); return; }
    g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    g_object_unref(dialog);
    g_autoptr(GError) error = NULL;
    /* Decode and shrink here, as the user; the helper receives only a fresh PNG. */
    int max = g_str_equal(which, "logo") ? 128 : 3840;
    g_autoptr(GdkPixbuf) picture = gdk_pixbuf_new_from_file_at_scale(path, max, max, TRUE, &error);
    if (!picture) { fg_error(error->message); return; }
    char *png = NULL;
    gsize length = 0;
    if (!gdk_pixbuf_save_to_buffer(picture, &png, &length, "png", &error, NULL)) { fg_error(error->message); return; }
    g_autoptr(GBytes) bytes = g_bytes_new_take(png, length);
    const char *args[] = {"set-image", which, NULL};
    helper(args, bytes);
}

static void choose_picture(GtkButton *button, gpointer which) {
    (void)button;
    GtkFileChooserNative *dialog = gtk_file_chooser_native_new(
        g_str_equal(which, "logo") ? "Choose a Logo" : "Choose a Background", fg_settings_window,
        GTK_FILE_CHOOSER_ACTION_OPEN, "Choose", "Cancel");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Pictures");
    gtk_file_filter_add_pixbuf_formats(filter);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    g_signal_connect(dialog, "response", G_CALLBACK(picture_chosen), which);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dialog));
}

static void reset_picture(GtkButton *button, gpointer which) {
    (void)button;
    const char *args[] = {"reset-image", which, NULL};
    helper(args, NULL);
}

static void picture_row(GtkWidget *group, const char *which, const char *title, const char *detail) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    GtkWidget *choose = gtk_button_new_with_label("Choose…");
    g_signal_connect(choose, "clicked", G_CALLBACK(choose_picture), (gpointer)which);
    GtkWidget *reset = gtk_button_new_with_label("Use Stillo's");
    g_signal_connect(reset, "clicked", G_CALLBACK(reset_picture), (gpointer)which);
    g_autofree char *current = value(which, "");
    gtk_widget_set_sensitive(reset, *current != 0);
    gtk_container_add(GTK_CONTAINER(box), choose);
    gtk_container_add(GTK_CONTAINER(box), reset);
    fg_row(group, title, detail, box);
}

/* ---- sessions ---- */

static void add_sessions(GtkComboBoxText *combo, const char *subdir, const char *suffix) {
    const char *const *dirs = g_get_system_data_dirs();
    for (int i = 0; dirs[i]; i++) {
        g_autofree char *dir = g_build_filename(dirs[i], subdir, NULL);
        g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
        const char *file;
        while (handle && (file = g_dir_read_name(handle))) {
            if (!g_str_has_suffix(file, ".desktop")) continue;
            g_autofree char *id = g_strndup(file, strlen(file) - 8);
            g_autofree char *path = g_build_filename(dir, file, NULL);
            g_autoptr(GKeyFile) key = g_key_file_new();
            if (!g_key_file_load_from_file(key, path, G_KEY_FILE_NONE, NULL)) continue;
            if (g_key_file_get_boolean(key, G_KEY_FILE_DESKTOP_GROUP, "NoDisplay", NULL)) continue;
            g_autofree char *name = g_key_file_get_locale_string(key, G_KEY_FILE_DESKTOP_GROUP, "Name", NULL, NULL);
            g_autofree char *label = g_strdup_printf("%s%s", name ? name : id, suffix);
            gtk_combo_box_text_append(combo, id, label);
        }
    }
}

static GtkWidget *session_combo(const char *current) {
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_widget_set_valign(combo, GTK_ALIGN_CENTER);
    add_sessions(GTK_COMBO_BOX_TEXT(combo), "wayland-sessions", "");
    add_sessions(GTK_COMBO_BOX_TEXT(combo), "xsessions", " (X11)");
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current))
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), "stillo-wayland");
    return combo;
}

/* ---- automatic login ---- */

static GtkWidget *autologin_switch, *autologin_session;

static void autologin_apply(void) {
    if (loading || fg_indexing()) return;
    if (!gtk_switch_get_active(GTK_SWITCH(autologin_switch))) {
        const char *args[] = {"autologin-off", NULL};
        helper(args, NULL);
        return;
    }
    const char *session = gtk_combo_box_get_active_id(GTK_COMBO_BOX(autologin_session));
    const char *args[] = {"autologin", g_get_user_name(), session ? session : "stillo-wayland", NULL};
    helper(args, NULL);
}

static void autologin_toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)toggle; (void)spec; (void)data;
    autologin_apply();
}

static void autologin_session_changed(GtkComboBox *combo, gpointer data) {
    (void)combo; (void)data;
    if (gtk_switch_get_active(GTK_SWITCH(autologin_switch))) autologin_apply();
}

/* ---- displays ---- */

static void use_layout(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    gboolean wayland = g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0;
    g_autoptr(GError) error = NULL;
    DisplayState *state = display_read(wayland, &error);
    if (!state) { fg_error(error ? error->message : "Cannot read the display layout."); return; }
    g_autofree char *preferred = display_preferred_connector();
    g_autoptr(GString) text = g_string_new(NULL);
    for (guint i = 0; i < state->heads->len; i++) {
        DisplayHead *head = g_ptr_array_index(state->heads, i);
        if (!head->enabled) { g_string_append_printf(text, "%s disabled\n", head->name); continue; }
        g_string_append(text, head->name);
        if (head->current >= 0 && head->current < (int)head->modes->len) {
            DisplayMode *mode = g_ptr_array_index(head->modes, head->current);
            g_string_append_printf(text, " mode=%dx%d@%.3f", mode->width, mode->height, mode->refresh);
        }
        g_string_append_printf(text, " position=%d,%d scale=%.2f", head->x, head->y, head->scale);
        if (preferred && g_str_equal(preferred, head->name)) g_string_append(text, " primary");
        g_string_append_c(text, '\n');
    }
    display_free(state);
    g_autoptr(GBytes) bytes = g_bytes_new(text->str, text->len);
    const char *args[] = {"set-displays", NULL};
    helper(args, bytes);
}

/* ---- the page ---- */

static gboolean greetd_in_use(void) {
    g_autofree char *link = g_file_read_link("/etc/systemd/system/display-manager.service", NULL);
    g_autofree char *toml = NULL;
    return link && g_str_has_suffix(link, "/greetd.service") &&
           g_file_get_contents("/etc/greetd/config.toml", &toml, NULL, NULL) && strstr(toml, "stillo-greeter-session");
}

static char *current_dm(void) {
    g_autofree char *link = g_file_read_link("/etc/systemd/system/display-manager.service", NULL);
    if (!link) return NULL;
    g_autofree char *base = g_path_get_basename(link);
    if (g_str_has_suffix(base, ".service")) base[strlen(base) - 8] = 0;
    return g_steal_pointer(&base);
}

void fg_login_screen_page(GtkWidget *body) {
    loading = TRUE;
    reload();
    gboolean installed = g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE);
    gboolean active = greetd_in_use();
    g_autofree char *dm = current_dm();

    GtkWidget *status = fg_group(body, "Login screen");
    if (!installed) {
        fg_row(status, "Stillo's login screen is not installed",
               "Install the stillo-greeter package to choose it. Your current login screen keeps working.", NULL);
    } else if (active) {
        fg_row(status, "Stillo's login screen is on",
               "greetd shows it at startup. To go back, run  sudo stillo-greeter-setup disable  and restart.", NULL);
    } else {
        g_autofree char *detail = g_strdup_printf(
            "This computer uses %s. To try Stillo's login screen, run  sudo stillo-greeter-setup enable  and restart; "
            "sudo stillo-greeter-setup disable  goes back. These settings apply once it is on.",
            dm ? dm : "another login screen");
        fg_row(status, "Stillo's login screen is off", detail, NULL);
    }

    GtkWidget *look = fg_group(body, "Appearance");
    static const char *const appearance[] = {"dark", "Dark", "light", "Light", NULL};
    choice_row(look, "appearance", "dark", "Appearance", "Text and controls over the blurred background.", appearance);
    picture_row(look, "background", "Background", "Shown blurred, as on the lock screen.");
    picture_row(look, "logo", "Logo", "Shown next to the computer's name at the top left.");
    static const char *const clock[] = {"24h", "24-hour", "12h", "12-hour", NULL};
    choice_row(look, "clock-format", "24h", "Clock", NULL, clock);

    GtkWidget *people = fg_group(body, "People");
    bool_row(people, "show-user-list", TRUE, "Show the list of people",
             "When off, everyone types their user name. Large lists (more than 12) always ask for the name.");
    list_row(people, "hidden-users", "Hidden people", "User names left out of the list, separated by commas.", "none");
    bool_row(people, "allow-manual-login", TRUE, "Allow typing a user name", "Shows \"Not listed?\" below the list.");
    bool_row(people, "show-power-menu", TRUE, "Show Sleep, Restart and Shut Down", NULL);

    GtkWidget *sessions = fg_group(body, "Sessions and keyboard");
    g_autofree char *default_session = value("default-session", "stillo-wayland");
    GtkWidget *session = session_combo(default_session);
    g_signal_connect(session, "changed", G_CALLBACK(combo_changed), "default-session");
    fg_row(sessions, "Default session", "For someone who has not logged in here before; the login screen remembers each "
           "person's last choice.", session);
    list_row(sessions, "keyboard-layouts", "Keyboard layouts",
             "Offered at the top right, such as us, de(nodeadkeys). Empty uses the system layout.", "system layout");

    GtkWidget *auto_group = fg_group(body, "Automatic login");
    autologin_switch = gtk_switch_new();
    gtk_widget_set_valign(autologin_switch, GTK_ALIGN_CENTER);
    g_autofree char *autologin_user = fg_login_screen_autologin_user();
    gboolean autologin_on = g_strcmp0(autologin_user, g_get_user_name()) == 0;
    gtk_switch_set_active(GTK_SWITCH(autologin_switch), autologin_on);
    gtk_widget_set_sensitive(autologin_switch, active || autologin_on);
    g_autofree char *who = g_strdup_printf("Log in as %s at startup", g_get_real_name());
    fg_row(auto_group, who, "Once per startup, without a password. Logging out or locking still asks for it. "
           "Anyone who can turn this computer on can use your account, so leave it off on laptops.", autologin_switch);
    g_autofree char *auto_session = NULL;
    g_autofree char *auto_text = NULL;
    if (g_file_get_contents("/etc/stillo/greeter/autologin", &auto_text, NULL, NULL)) {
        char *line = strstr(auto_text, "session=");
        if (line) auto_session = g_strndup(line + 8, strcspn(line + 8, "\n"));
    }
    autologin_session = session_combo(auto_session ? auto_session : default_session);
    fg_row(auto_group, "Session", NULL, autologin_session);
    g_signal_connect(autologin_switch, "notify::active", G_CALLBACK(autologin_toggled), NULL);
    g_signal_connect(autologin_session, "changed", G_CALLBACK(autologin_session_changed), NULL);

    GtkWidget *displays = fg_group(body, "Displays");
    GtkWidget *use = gtk_button_new_with_label("Use Current Layout");
    gtk_widget_set_valign(use, GTK_ALIGN_CENTER);
    g_signal_connect(use, "clicked", G_CALLBACK(use_layout), NULL);
    fg_row(displays, "Arrangement on the login screen",
           "Copies this session's resolutions, refresh rates, scales, positions and main display. Without it the login "
           "screen uses each display's preferred mode. Set it from the Stillo (Wayland) session: Xorg can name "
           "connectors differently.", use);
    static const char *const blank[] = {"60", "1 minute", "300", "5 minutes", "900", "15 minutes", "0", "Never", NULL};
    choice_row(displays, "blank-after", "300", "Turn displays off when idle", NULL, blank);

    GtkWidget *access = fg_group(body, "Accessibility at the login screen");
    bool_row(access, "large-text", FALSE, "Larger text", NULL);
    bool_row(access, "high-contrast", FALSE, "High contrast", NULL);
    bool_row(access, "reduce-motion", FALSE, "Reduce motion", NULL);
    bool_row(access, "screen-reader", FALSE, "Screen reader", "Starts Orca with the login screen, if it is installed.");
    fg_row(access, "Change these at the login screen too", "Its accessibility menu at the top right.", NULL);

    GtkWidget *groups[] = {look, people, sessions, auto_group, displays, access};
    for (gsize i = 0; !installed && i < G_N_ELEMENTS(groups); i++) gtk_widget_set_sensitive(groups[i], FALSE);
    loading = FALSE;
}

/* ---- for Settings > Users ---- */

gboolean fg_login_screen_in_use(void) {
    return g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE) && greetd_in_use();
}

/* The person greetd logs in at startup: the user of the [initial_session] that stillo-greeter-config writes. */
char *fg_login_screen_autologin_user(void) {
    g_autofree char *toml = NULL;
    if (!g_file_test("/etc/stillo/greeter/autologin", G_FILE_TEST_EXISTS) ||
        !g_file_get_contents("/etc/greetd/config.toml", &toml, NULL, NULL))
        return NULL;
    char *section = strstr(toml, "\n[initial_session]");
    if (!section) return NULL;
    g_auto(GStrv) lines = g_strsplit(section + 1, "\n", -1);
    for (int i = 1; lines[i] && lines[i][0] != '['; i++) {
        char *line = g_strstrip(lines[i]);
        if (!g_str_has_prefix(line, "user")) continue;
        char *open = strchr(line, '"'), *close = open ? strrchr(line, '"') : NULL;
        if (open && close > open + 1) return g_strndup(open + 1, close - open - 1);
    }
    return NULL;
}

/* Turns automatic login on for one person, keeping the session already chosen, or off with NULL. */
void fg_login_screen_set_autologin(const char *user) {
    if (fg_indexing()) return;
    if (!user) {
        const char *args[] = {"autologin-off", NULL};
        helper(args, NULL);
        return;
    }
    reload();
    g_autofree char *session = value("default-session", "stillo-wayland");
    g_autofree char *text = NULL;
    if (g_file_get_contents("/etc/stillo/greeter/autologin", &text, NULL, NULL)) {
        char *line = strstr(text, "session=");
        if (line) {
            g_free(session);
            session = g_strndup(line + 8, strcspn(line + 8, "\n"));
        }
    }
    const char *args[] = {"autologin", user, session, NULL};
    helper(args, NULL);
}
