/* Settings > Users: the person's own account and, for administrators, everyone else's.
 *
 * Everything goes through AccountsService (org.freedesktop.Accounts), which checks each change with polkit:
 * people change their own name and picture freely, while account types, other people's passwords and adding
 * or removing people ask for an administrator's password. A person's own password is changed with passwd(1)
 * on a pseudo-terminal, so PAM checks the current password and the password rules, as GNOME does.
 *
 * Automatic login follows the login screen in use: with Stillo's login screen it is the [initial_session]
 * that stillo-greeter-config writes (see loginscreen.c); otherwise AccountsService's AutomaticLogin, which
 * GDM reads. */
#define _GNU_SOURCE
#include "settings.h"
#include "users.h"
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define ACCOUNTS "org.freedesktop.Accounts"
#define ACCOUNTS_PATH "/org/freedesktop/Accounts"
#define USER_IFACE "org.freedesktop.Accounts.User"

typedef struct {
    char *path, *name, *real_name, *icon;
    guint64 uid;
    int type; /* 0 standard, 1 administrator */
    gboolean autologin, locked, system, logged_in;
} User;

static GDBusConnection *sys;
static GPtrArray *people; /* of User, the person first */
static gboolean loaded, available, building;
static char *greetd_autologin; /* with Stillo's login screen: who it logs in at startup */
static gboolean stillo_greeter;
static char *shown; /* the object path of the person whose subpage is shown */
static GtkWidget *side_avatar, *side_name;

static void user_free(gpointer data) {
    User *u = data;
    g_free(u->path);
    g_free(u->name);
    g_free(u->real_name);
    g_free(u->icon);
    g_free(u);
}

static const char *display_name(const User *u) {
    return u->real_name && *u->real_name ? u->real_name : u->name;
}

static const char *type_name(int type) {
    return type == 1 ? "Administrator" : "Standard";
}

/* ---- reading AccountsService ---- */

static User *read_user(const char *path) {
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        sys, ACCOUNTS, path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", USER_IFACE),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
    if (!reply) return NULL;
    g_autoptr(GVariant) props = g_variant_get_child_value(reply, 0);
    User *u = g_new0(User, 1);
    u->path = g_strdup(path);
    g_variant_lookup(props, "UserName", "s", &u->name);
    g_variant_lookup(props, "RealName", "s", &u->real_name);
    g_variant_lookup(props, "IconFile", "s", &u->icon);
    g_variant_lookup(props, "Uid", "t", &u->uid);
    g_variant_lookup(props, "AccountType", "i", &u->type);
    g_variant_lookup(props, "AutomaticLogin", "b", &u->autologin);
    g_variant_lookup(props, "Locked", "b", &u->locked);
    g_variant_lookup(props, "SystemAccount", "b", &u->system);
    if (!u->name) {
        user_free(u);
        return NULL;
    }
    return u;
}

static gboolean has_path(const char *path) {
    for (guint i = 0; i < people->len; i++)
        if (g_str_equal(((User *)people->pdata[i])->path, path)) return TRUE;
    return FALSE;
}

static int by_name(gconstpointer a, gconstpointer b) {
    const User *x = *(User *const *)a, *y = *(User *const *)b;
    gboolean x_me = x->uid == getuid(), y_me = y->uid == getuid();
    if (x_me != y_me) return x_me ? -1 : 1;
    return g_utf8_collate(display_name(x), display_name(y));
}

static void signal_arrived(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                           const char *name, GVariant *parameters, gpointer data);
static void update_sidebar(void);

static void watch(void) {
    static gboolean watching;
    if (watching || !sys) return;
    watching = TRUE;
    g_dbus_connection_signal_subscribe(sys, ACCOUNTS, ACCOUNTS, NULL, ACCOUNTS_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                       signal_arrived, NULL, NULL);
    g_dbus_connection_signal_subscribe(sys, ACCOUNTS, USER_IFACE, "Changed", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                       signal_arrived, NULL, NULL);
}

static void load(void) {
    if (loaded) return;
    loaded = TRUE;
    available = FALSE;
    if (people) g_ptr_array_unref(people);
    people = g_ptr_array_new_with_free_func(user_free);
    if (!sys) sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!sys) return;
    watch();
    g_autoptr(GVariant) list = g_dbus_connection_call_sync(sys, ACCOUNTS, ACCOUNTS_PATH, ACCOUNTS, "ListCachedUsers",
                                                           NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 5000,
                                                           NULL, NULL);
    if (!list) return;
    available = TRUE;
    g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GVariantIter) iter = NULL;
    const char *path;
    g_variant_get(list, "(ao)", &iter);
    while (g_variant_iter_next(iter, "&o", &path)) g_ptr_array_add(paths, g_strdup(path));
    /* The person always appears, even when AccountsService does not list them yet. */
    g_autoptr(GVariant) mine = g_dbus_connection_call_sync(
        sys, ACCOUNTS, ACCOUNTS_PATH, ACCOUNTS, "FindUserById", g_variant_new("(x)", (gint64)getuid()),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
    if (mine) {
        g_variant_get(mine, "(&o)", &path);
        g_ptr_array_add(paths, g_strdup(path));
    }
    for (guint i = 0; i < paths->len; i++) {
        if (has_path(paths->pdata[i])) continue;
        User *u = read_user(paths->pdata[i]);
        if (!u) continue;
        if (u->system && u->uid != getuid()) {
            user_free(u);
            continue;
        }
        g_ptr_array_add(people, u);
    }
    /* Who is logged in now, from logind: they cannot be removed. */
    g_autoptr(GVariant) sessions = g_dbus_connection_call_sync(
        sys, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "ListUsers", NULL,
        G_VARIANT_TYPE("(a(uso))"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL);
    if (sessions) {
        g_autoptr(GVariantIter) it = NULL;
        guint32 uid;
        g_variant_get(sessions, "(a(uso))", &it);
        while (g_variant_iter_next(it, "(u&s&o)", &uid, NULL, NULL))
            for (guint i = 0; i < people->len; i++)
                if (((User *)people->pdata[i])->uid == uid) ((User *)people->pdata[i])->logged_in = TRUE;
    }
    g_ptr_array_sort(people, by_name);
    stillo_greeter = fg_login_screen_in_use();
    g_free(greetd_autologin);
    greetd_autologin = stillo_greeter ? fg_login_screen_autologin_user() : NULL;
    update_sidebar();
}

static User *me(void) {
    for (guint i = 0; people && i < people->len; i++)
        if (((User *)people->pdata[i])->uid == getuid()) return people->pdata[i];
    return NULL;
}

static User *find_path(const char *path) {
    for (guint i = 0; path && people && i < people->len; i++)
        if (g_str_equal(((User *)people->pdata[i])->path, path)) return people->pdata[i];
    return NULL;
}

static gboolean is_admin(void) {
    User *u = me();
    return u && u->type == 1;
}

static guint admin_count(void) {
    guint n = 0;
    for (guint i = 0; i < people->len; i++)
        if (((User *)people->pdata[i])->type == 1 && !((User *)people->pdata[i])->locked) n++;
    return n;
}

static gboolean logs_in_automatically(const User *u) {
    return stillo_greeter ? g_strcmp0(greetd_autologin, u->name) == 0 : u->autologin;
}

static void update_sidebar(void) {
    if (!side_avatar) return;
    User *u = loaded && available ? me() : NULL;
    g_autofree char *guess = g_build_filename("/var/lib/AccountsService/icons", g_get_user_name(), NULL);
    const char *name = u ? display_name(u) : g_get_real_name();
    if (!name || !*name || g_str_equal(name, "Unknown")) name = g_get_user_name();
    fg_avatar_set(side_avatar, u ? u->icon : guess, name);
    gtk_label_set_text(GTK_LABEL(side_name), name);
}

static void signal_arrived(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                           const char *name, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)name; (void)parameters; (void)data;
    loaded = FALSE;
    load();
    if (fg_settings_page == USERS) fg_refresh_later();
}

/* ---- changing AccountsService ---- */

typedef void (*Done)(GVariant *reply, gpointer data);
typedef struct {
    Done done;
    gpointer data;
    char *what;
} Pending;

static void call_finished(GObject *source, GAsyncResult *result, gpointer data) {
    Pending *p = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (error) {
        gboolean denied = g_dbus_error_is_remote_error(error) &&
                          strstr(g_dbus_error_get_remote_error(error) ? g_dbus_error_get_remote_error(error) : "",
                                 "PermissionDenied");
        g_dbus_error_strip_remote_error(error);
        g_autofree char *text = denied ? g_strdup_printf("%s was not changed: an administrator's password is needed.",
                                                         p->what)
                                       : g_strdup_printf("%s could not be changed: %s", p->what, error->message);
        fg_error(text);
        loaded = FALSE;
        fg_refresh_later();
    }
    if (p->done) p->done(error ? NULL : reply, p->data);
    g_free(p->what);
    g_free(p);
}

/* Calls a method that may ask for an administrator's password, so it has no timeout. */
static void change(const char *path, const char *method, GVariant *args, const char *what, Done done, gpointer data) {
    if (!sys || building || fg_indexing()) {
        if (args) g_variant_unref(g_variant_ref_sink(args));
        return;
    }
    Pending *p = g_new0(Pending, 1);
    p->done = done;
    p->data = data;
    p->what = g_strdup(what);
    const char *iface = g_str_equal(path, ACCOUNTS_PATH) ? ACCOUNTS : USER_IFACE;
    g_dbus_connection_call(sys, ACCOUNTS, path, iface, method, args, NULL,
                           G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, call_finished, p);
}

/* ---- the picture ---- */

static void picture_saved(GVariant *reply, gpointer data) {
    (void)reply;
    char *file = data;
    g_unlink(file);
    g_free(file);
}

static void picture_done(GdkPixbuf *picture, gboolean remove, gpointer data) {
    const char *path = data;
    if (remove) {
        change(path, "SetIconFile", g_variant_new("(s)", ""), "The picture", NULL, NULL);
        return;
    }
    if (!picture) return;
    /* AccountsService copies the file into its own folder, reading it as us. */
    g_autofree char *dir = g_build_filename(g_get_user_runtime_dir(), "stillo-settings", NULL);
    g_mkdir_with_parents(dir, 0700);
    char *file = g_build_filename(dir, "picture-XXXXXX.png", NULL);
    int fd = g_mkstemp_full(file, O_WRONLY, 0600);
    if (fd < 0) {
        fg_error("The picture could not be saved.");
        g_free(file);
        return;
    }
    close(fd);
    g_autoptr(GError) error = NULL;
    if (!gdk_pixbuf_save(picture, file, "png", &error, NULL)) {
        fg_error(error->message);
        g_unlink(file);
        g_free(file);
        return;
    }
    change(path, "SetIconFile", g_variant_new("(s)", file), "The picture", picture_saved, file);
}

static void edit_picture(GtkButton *button, gpointer data) {
    (void)button;
    User *u = find_path(data);
    if (!u) return;
    fg_picture_dialog(fg_settings_window, display_name(u), u->icon, picture_done, g_strdup(u->path), g_free);
}

/* The large picture, name and account type at the top of a page. */
static void hero(GtkWidget *body, User *u, gboolean editable) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(box, 4);
    GtkWidget *avatar = fg_avatar_new(104);
    fg_avatar_set(avatar, u->icon, display_name(u));
    if (editable) {
        GtkWidget *button = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-avatar-button");
        GtkWidget *overlay = gtk_overlay_new();
        gtk_container_add(GTK_CONTAINER(overlay), avatar);
        GtkWidget *edit = gtk_label_new("Edit");
        gtk_style_context_add_class(gtk_widget_get_style_context(edit), "fg-avatar-edit");
        gtk_widget_set_halign(edit, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(edit, GTK_ALIGN_END);
        gtk_widget_set_margin_bottom(edit, 6);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), edit);
        gtk_container_add(GTK_CONTAINER(button), overlay);
        gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
        g_autofree char *spoken = g_strdup_printf("Change the picture of %s", display_name(u));
        atk_object_set_name(gtk_widget_get_accessible(button), spoken);
        gtk_widget_set_tooltip_text(button, "Change Picture");
        g_signal_connect_data(button, "clicked", G_CALLBACK(edit_picture), g_strdup(u->path),
                              (GClosureNotify)(void (*)(void))g_free, 0);
        gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);
    } else {
        gtk_box_pack_start(GTK_BOX(box), avatar, FALSE, FALSE, 0);
    }
    GtkWidget *name = gtk_label_new(display_name(u));
    gtk_style_context_add_class(gtk_widget_get_style_context(name), "fg-profile-name");
    gtk_label_set_selectable(GTK_LABEL(name), FALSE);
    gtk_box_pack_start(GTK_BOX(box), name, FALSE, FALSE, 4);
    g_autofree char *detail = g_strdup_printf("%s · %s%s", u->name, type_name(u->type),
                                              u->uid != getuid() && u->logged_in ? " · Logged in" : "");
    GtkWidget *line = gtk_label_new(detail);
    gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-detail");
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), box, FALSE, FALSE, 0);
}

/* ---- name, account type, automatic login ---- */

static void commit_name(GtkEntry *entry) {
    User *u = find_path(g_object_get_data(G_OBJECT(entry), "fg-path"));
    if (!u) return;
    g_autofree char *text = g_strstrip(g_strdup(gtk_entry_get_text(entry)));
    if (!*text) {
        gtk_entry_set_text(entry, display_name(u));
        return;
    }
    if (g_strcmp0(text, u->real_name) == 0) return;
    g_free(u->real_name);
    u->real_name = g_strdup(text);
    change(u->path, "SetRealName", g_variant_new("(s)", text), "The name", NULL, NULL);
}

static void name_activated(GtkEntry *entry, gpointer data) {
    (void)data;
    commit_name(entry);
}

static gboolean name_left(GtkWidget *entry, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    commit_name(GTK_ENTRY(entry));
    return FALSE;
}

static GtkWidget *name_entry(User *u) {
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), display_name(u));
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 24);
    gtk_entry_set_max_length(GTK_ENTRY(entry), 255);
    g_object_set_data_full(G_OBJECT(entry), "fg-path", g_strdup(u->path), g_free);
    g_signal_connect(entry, "activate", G_CALLBACK(name_activated), NULL);
    g_signal_connect(entry, "focus-out-event", G_CALLBACK(name_left), NULL);
    return entry;
}

static void type_changed(GtkComboBox *combo, gpointer data) {
    (void)data;
    User *u = find_path(g_object_get_data(G_OBJECT(combo), "fg-path"));
    const char *id = gtk_combo_box_get_active_id(combo);
    if (!u || !id) return;
    int type = atoi(id);
    if (type == u->type) return;
    change(u->path, "SetAccountType", g_variant_new("(i)", type), "The account type", NULL, NULL);
}

static GtkWidget *type_control(User *u, gboolean editable, const char **detail) {
    *detail = u->type == 1 ? "Can install software, change system settings and manage other people."
                           : "Can use apps and change their own settings.";
    if (!editable) {
        GtkWidget *value = gtk_label_new(type_name(u->type));
        gtk_style_context_add_class(gtk_widget_get_style_context(value), "fg-value");
        return value;
    }
    GtkWidget *combo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "0", "Standard");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), "1", "Administrator");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), u->type == 1 ? "1" : "0");
    g_object_set_data_full(G_OBJECT(combo), "fg-path", g_strdup(u->path), g_free);
    if (u->type == 1 && admin_count() <= 1) {
        gtk_widget_set_sensitive(combo, FALSE);
        *detail = "The only administrator stays one, so someone can always manage this computer.";
    }
    g_signal_connect(combo, "changed", G_CALLBACK(type_changed), NULL);
    return combo;
}

static void autologin_toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec; (void)data;
    if (building) return;
    User *u = find_path(g_object_get_data(G_OBJECT(toggle), "fg-path"));
    if (!u) return;
    gboolean on = gtk_switch_get_active(toggle);
    if (stillo_greeter) {
        /* Turning it off for someone who is not the one logged in automatically changes nothing. */
        if (!on && g_strcmp0(greetd_autologin, u->name) != 0) return;
        fg_login_screen_set_autologin(on ? u->name : NULL);
    } else {
        change(u->path, "SetAutomaticLogin", g_variant_new("(b)", on), "Automatic login", NULL, NULL);
    }
}

static GtkWidget *autologin_switch(User *u) {
    GtkWidget *toggle = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(toggle), logs_in_automatically(u));
    g_object_set_data_full(G_OBJECT(toggle), "fg-path", g_strdup(u->path), g_free);
    g_signal_connect(toggle, "notify::active", G_CALLBACK(autologin_toggled), NULL);
    return toggle;
}

static const char *autologin_detail(const User *u) {
    for (guint i = 0; i < people->len; i++) {
        User *other = people->pdata[i];
        if (other != u && logs_in_automatically(other))
            return "Only one person can log in automatically; turning this on turns it off for the other.";
    }
    return "Starts the desktop at power-on without a password. Anyone who can turn this computer on can use the "
           "account, so leave it off on laptops.";
}

/* ---- passwords ---- */

typedef struct {
    GtkWidget *dialog, *current, *fresh, *verify, *meter, *strength, *error, *ok, *spinner;
    GtkWidget *full_name, *user_name, *admin, *avatar; /* only when adding someone */
    char *path, *name;
    gboolean own, adding, user_name_edited, filling;
    /* passwd(1) on a pseudo-terminal */
    pid_t pid;
    int fd;
    guint io, child, timeout;
    GString *out;
    gsize seen;
    int new_prompts;
    gboolean sent_current;
    char *refused;
} Pw;

static void pw_stop(Pw *p) {
    if (p->io) g_source_remove(p->io);
    if (p->timeout) g_source_remove(p->timeout);
    p->io = p->timeout = 0;
    if (p->pid > 0) kill(p->pid, SIGTERM);
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
}

static void pw_free(gpointer data) {
    Pw *p = data;
    pw_stop(p);
    if (p->child) g_source_remove(p->child);
    if (p->out) g_string_free(p->out, TRUE);
    g_free(p->refused);
    g_free(p->path);
    g_free(p->name);
    g_free(p);
}

static void pw_busy(Pw *p, gboolean busy) {
    gtk_widget_set_visible(p->spinner, busy);
    if (busy) gtk_spinner_start(GTK_SPINNER(p->spinner));
    else gtk_spinner_stop(GTK_SPINNER(p->spinner));
    gtk_widget_set_sensitive(p->ok, !busy);
    GtkWidget *fields[] = {p->current, p->fresh, p->verify, p->full_name, p->user_name, p->admin};
    for (guint i = 0; i < G_N_ELEMENTS(fields); i++)
        if (fields[i]) gtk_widget_set_sensitive(fields[i], !busy);
}

static void pw_error(Pw *p, const char *text) {
    gtk_label_set_text(GTK_LABEL(p->error), text);
    gtk_widget_set_visible(p->error, text && *text);
}

/* A rough guide that matches common advice; PAM's own rules still decide for the person's password. */
static int strength(const char *password, const char *user) {
    glong length = g_utf8_strlen(password, -1);
    if (length == 0) return 0;
    gboolean lower = FALSE, upper = FALSE, digit = FALSE, other = FALSE;
    for (const char *c = password; *c; c = g_utf8_next_char(c)) {
        gunichar ch = g_utf8_get_char(c);
        if (g_unichar_islower(ch)) lower = TRUE;
        else if (g_unichar_isupper(ch)) upper = TRUE;
        else if (g_unichar_isdigit(ch)) digit = TRUE;
        else other = TRUE;
    }
    int classes = lower + upper + digit + other;
    int score = length >= 8 ? 1 : 0;
    if (length >= 12) score++;
    if (length >= 16) score++;
    if (classes >= 3 && length >= 8) score++;
    if (user && *user && strstr(password, user)) score = MIN(score, 1);
    return CLAMP(score, length >= 8 ? 1 : 0, 4);
}

static void pw_changed(GtkEditable *editable, gpointer data) {
    (void)editable;
    Pw *p = data;
    const char *fresh = gtk_entry_get_text(GTK_ENTRY(p->fresh));
    const char *verify = gtk_entry_get_text(GTK_ENTRY(p->verify));
    int score = strength(fresh, p->name);
    gtk_level_bar_set_value(GTK_LEVEL_BAR(p->meter), score);
    static const char *const words[] = {"Use at least 8 characters.", "Weak: longer is better.",
                                        "Fair: add more words or characters.", "Good", "Strong"};
    const char *word = *fresh ? words[score] : "";
    if (*fresh && *verify && !g_str_equal(fresh, verify)) word = "The passwords do not match.";
    gtk_label_set_text(GTK_LABEL(p->strength), word);
    gboolean ready = *fresh && g_str_equal(fresh, verify) && (!p->own || *gtk_entry_get_text(GTK_ENTRY(p->current)));
    if (p->adding) {
        const char *user = gtk_entry_get_text(GTK_ENTRY(p->user_name));
        ready = ready && *user && *gtk_entry_get_text(GTK_ENTRY(p->full_name));
    }
    gtk_widget_set_sensitive(p->ok, ready);
    pw_error(p, NULL);
}

/* ---- the person's own password, through passwd(1) ---- */

static void pw_write(Pw *p, GtkWidget *entry) {
    const char *text = gtk_entry_get_text(GTK_ENTRY(entry));
    if (write(p->fd, text, strlen(text)) < 0 || write(p->fd, "\n", 1) < 0) pw_stop(p);
}

static gboolean pw_output(int fd, GIOCondition condition, gpointer data) {
    (void)condition;
    Pw *p = data;
    char buffer[512];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0) g_string_append_len(p->out, buffer, n);
    gboolean ended = n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
    /* Prompts end the output so far with "password:" and no newline. */
    const char *fresh = p->out->str + p->seen;
    const char *refusal = strstr(fresh, "BAD PASSWORD:");
    if (refusal && !p->refused) {
        refusal += strlen("BAD PASSWORD:");
        p->refused = g_strstrip(g_strndup(refusal, strcspn(refusal, "\r\n")));
    }
    const char *line = strrchr(p->out->str, '\n');
    line = line ? line + 1 : p->out->str;
    g_autofree char *prompt = g_ascii_strdown(line, -1);
    g_strstrip(prompt);
    if ((gsize)(line - p->out->str) >= p->seen && g_str_has_suffix(prompt, ":") && strstr(prompt, "password")) {
        p->seen = p->out->len;
        if (strstr(prompt, "current") || (!p->sent_current && !strstr(prompt, "new") && !strstr(prompt, "retype"))) {
            p->sent_current = TRUE;
            pw_write(p, p->current);
        } else if (++p->new_prompts > 2 || p->refused) {
            /* Asked again: the new password was refused or did not match. */
            pw_stop(p);
            return G_SOURCE_REMOVE;
        } else {
            pw_write(p, p->fresh);
        }
    }
    if (ended) {
        p->io = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean pw_too_slow(gpointer data) {
    Pw *p = data;
    p->timeout = 0;
    g_free(p->refused);
    p->refused = g_strdup("passwd did not answer.");
    pw_stop(p);
    return G_SOURCE_REMOVE;
}

static void pw_exited(GPid pid, int status, gpointer data) {
    (void)pid;
    Pw *p = data;
    p->child = 0;
    p->pid = -1;
    if (p->io) pw_output(p->fd, G_IO_IN, p); /* the last words */
    pw_stop(p);
    gboolean ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && !p->refused;
    if (ok) {
        gtk_widget_destroy(p->dialog);
        return;
    }
    pw_busy(p, FALSE);
    const char *out = p->out->str;
    if (p->refused) {
        g_autofree char *text = g_strdup_printf("This password is not allowed: %s", p->refused);
        pw_error(p, text);
        gtk_widget_grab_focus(p->fresh);
    } else if (strstr(out, "manipulation error") || strstr(out, "Authentication failure") ||
               strstr(out, "incorrect") || strstr(out, "Authentication token")) {
        pw_error(p, "The current password is not correct.");
        gtk_editable_select_region(GTK_EDITABLE(p->current), 0, -1);
        gtk_widget_grab_focus(p->current);
    } else {
        /* The last thing passwd said. */
        g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
        const char *last = "The password was not changed.";
        for (int i = 0; lines[i]; i++) {
            char *l = g_strstrip(lines[i]);
            if (*l && !strstr(l, "password:") && !g_str_has_prefix(l, "Changing password")) last = l;
        }
        pw_error(p, last);
    }
    g_string_truncate(p->out, 0);
}

static void own_password(Pw *p) {
    const char *program = g_getenv("STILLO_PASSWD_PROGRAM"); /* tests use a stand-in */
    g_autofree char *passwd = g_find_program_in_path(program && *program ? program : "passwd");
    if (!passwd) {
        pw_error(p, "passwd is not installed.");
        return;
    }
    /* Everything the child needs is made before fork: only exec runs after it. */
    char **env = g_get_environ();
    env = g_environ_setenv(env, "LC_ALL", "C", TRUE);
    env = g_environ_setenv(env, "LANG", "C", TRUE);
    char *argv[] = {passwd, NULL};
    int fd;
    pid_t pid = forkpty(&fd, NULL, NULL, NULL);
    if (pid == 0) {
        execve(passwd, argv, env);
        _exit(127);
    }
    g_strfreev(env);
    if (pid < 0) {
        pw_error(p, g_strerror(errno));
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    p->fd = fd;
    p->pid = pid;
    p->seen = 0;
    p->new_prompts = 0;
    p->sent_current = FALSE;
    g_clear_pointer(&p->refused, g_free);
    g_string_truncate(p->out, 0);
    pw_busy(p, TRUE);
    p->io = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, pw_output, p);
    p->child = g_child_watch_add(pid, pw_exited, p);
    p->timeout = g_timeout_add_seconds(30, pw_too_slow, p);
}

/* ---- someone else's password, or a new person's: AccountsService stores a crypt(3) hash ---- */

static char *hash_password(const char *password) {
    char *salt = crypt_gensalt_ra(NULL, 0, NULL, 0); /* the system's preferred method, yescrypt on Arch */
    if (!salt) return NULL;
    struct crypt_data *work = g_new0(struct crypt_data, 1);
    const char *hash = crypt_r(password, salt, work);
    char *out = hash && hash[0] != '*' ? g_strdup(hash) : NULL;
    explicit_bzero(work, sizeof *work);
    g_free(work);
    free(salt);
    return out;
}

static void password_set(GVariant *reply, gpointer data) {
    GtkWidget *dialog = data;
    if (reply) gtk_widget_destroy(dialog);
    else {
        Pw *p = g_object_get_data(G_OBJECT(dialog), "fg-pw");
        pw_busy(p, FALSE);
    }
    g_object_unref(dialog);
}

static void set_password(Pw *p, const char *path) {
    g_autofree char *hash = hash_password(gtk_entry_get_text(GTK_ENTRY(p->fresh)));
    if (!hash) {
        pw_error(p, "The password could not be encrypted.");
        return;
    }
    pw_busy(p, TRUE);
    change(path, "SetPassword", g_variant_new("(ss)", hash, ""), "The password", password_set,
           g_object_ref(p->dialog));
    explicit_bzero(hash, strlen(hash));
}

/* ---- adding someone ---- */

static gboolean valid_user_name(const char *name) {
    return g_regex_match_simple("^[a-z_][a-z0-9_-]{0,31}$", name, 0, 0);
}

static void user_created(GVariant *reply, gpointer data) {
    GtkWidget *dialog = data;
    Pw *p = g_object_get_data(G_OBJECT(dialog), "fg-pw");
    if (!reply) {
        pw_busy(p, FALSE);
        g_object_unref(dialog);
        return;
    }
    const char *path;
    g_variant_get(reply, "(&o)", &path);
    set_password(p, path);
    g_object_unref(dialog);
}

static void add_person(Pw *p) {
    const char *user = gtk_entry_get_text(GTK_ENTRY(p->user_name));
    g_autofree char *full = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(p->full_name))));
    if (!valid_user_name(user)) {
        pw_error(p, "A user name starts with a lowercase letter and has only lowercase letters, digits, - and _.");
        gtk_widget_grab_focus(p->user_name);
        return;
    }
    if (getpwnam(user)) {
        pw_error(p, "This user name is taken.");
        gtk_widget_grab_focus(p->user_name);
        return;
    }
    int type = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->admin)) ? 1 : 0;
    pw_busy(p, TRUE);
    change(ACCOUNTS_PATH, "CreateUser", g_variant_new("(ssi)", user, full, type), "The new account", user_created,
           g_object_ref(p->dialog));
}

/* A user name from a full name: "Anna Maria Berg" gives "anna", then "annab", "anna2"... */
static char *suggest_user_name(const char *full) {
    g_autofree char *ascii = g_str_to_ascii(full, NULL);
    g_autofree char *lower = g_ascii_strdown(ascii, -1);
    g_auto(GStrv) words = g_strsplit_set(lower, " \t-.", -1);
    GString *first = g_string_new(NULL), *last = g_string_new(NULL);
    for (int i = 0; words[i]; i++) {
        GString *target = first->len ? last : first;
        if (first->len) g_string_truncate(last, 0);
        for (const char *c = words[i]; *c; c++)
            if (g_ascii_isalnum(*c) || *c == '_') g_string_append_c(target, *c);
    }
    while (first->len && g_ascii_isdigit(first->str[0])) g_string_erase(first, 0, 1);
    g_autofree char *base = g_string_free(first, FALSE);
    g_autofree char *surname = g_string_free(last, FALSE);
    if (!*base) return g_strdup("");
    if (strlen(base) > 24) base[24] = 0;
    if (!getpwnam(base)) return g_strdup(base);
    if (*surname) {
        char *withinitial = g_strdup_printf("%s%c", base, surname[0]);
        if (!getpwnam(withinitial)) return withinitial;
        g_free(withinitial);
    }
    for (int n = 2; n < 100; n++) {
        char *numbered = g_strdup_printf("%s%d", base, n);
        if (!getpwnam(numbered)) return numbered;
        g_free(numbered);
    }
    return g_strdup(base);
}

static void full_name_changed(GtkEditable *editable, gpointer data) {
    Pw *p = data;
    if (!p->user_name_edited) {
        g_autofree char *user = suggest_user_name(gtk_entry_get_text(GTK_ENTRY(editable)));
        p->filling = TRUE;
        gtk_entry_set_text(GTK_ENTRY(p->user_name), user);
        p->filling = FALSE;
    }
    fg_avatar_set(p->avatar, NULL, gtk_entry_get_text(GTK_ENTRY(editable)));
    pw_changed(editable, p);
}

static void user_name_changed(GtkEditable *editable, gpointer data) {
    Pw *p = data;
    if (!p->filling) p->user_name_edited = *gtk_entry_get_text(GTK_ENTRY(editable)) != 0;
    pw_changed(editable, p);
}

/* ---- the password and add-person dialogs ---- */

static void pw_response(GtkDialog *dialog, int id, gpointer data) {
    Pw *p = data;
    if (id != GTK_RESPONSE_OK) {
        gtk_widget_destroy(GTK_WIDGET(dialog));
        return;
    }
    if (!gtk_widget_get_sensitive(p->ok)) return;
    if (p->adding) add_person(p);
    else if (p->own) own_password(p);
    else set_password(p, p->path);
}

static GtkWidget *field(GtkWidget *grid, int row, const char *title, gboolean secret) {
    GtkWidget *name = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(name), 1);
    gtk_style_context_add_class(gtk_widget_get_style_context(name), "fg-field-label");
    gtk_grid_attach(GTK_GRID(grid), name, 0, row, 1, 1);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 26);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    if (secret) {
        gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
    }
    gtk_widget_set_hexpand(entry, TRUE);
    atk_object_set_name(gtk_widget_get_accessible(entry), title);
    gtk_label_set_mnemonic_widget(GTK_LABEL(name), entry);
    gtk_grid_attach(GTK_GRID(grid), entry, 1, row, 1, 1);
    return entry;
}

static void password_dialog(User *u, gboolean adding) {
    Pw *p = g_new0(Pw, 1);
    p->fd = -1;
    p->pid = -1;
    p->out = g_string_new(NULL);
    p->adding = adding;
    p->own = !adding && u->uid == getuid();
    p->path = adding ? NULL : g_strdup(u->path);
    p->name = adding ? NULL : g_strdup(u->name);
    const char *title = adding ? "Add Person" : p->own ? "Change Password" : "Set Password";
    p->dialog = g_object_new(GTK_TYPE_DIALOG, "use-header-bar", FALSE, "transient-for", fg_settings_window, "modal",
                             TRUE, "title", title, "resizable", FALSE, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->dialog), "fg-sheet");
    g_object_set_data_full(G_OBJECT(p->dialog), "fg-pw", p, pw_free);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(p->dialog));
    gtk_box_set_spacing(GTK_BOX(box), 12);
    gtk_container_set_border_width(GTK_CONTAINER(box), 22);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    GtkWidget *icon;
    if (adding) {
        icon = p->avatar = fg_avatar_new(52);
        fg_avatar_set(icon, NULL, "");
    } else {
        icon = fg_avatar_new(52);
        fg_avatar_set(icon, u->icon, display_name(u));
    }
    gtk_box_pack_start(GTK_BOX(top), icon, FALSE, FALSE, 0);
    GtkWidget *words = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(words, GTK_ALIGN_CENTER);
    GtkWidget *heading = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(heading), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(heading), "fg-sheet-title");
    gtk_box_pack_start(GTK_BOX(words), heading, FALSE, FALSE, 0);
    g_autofree char *about =
        adding ? g_strdup("They get their own files, settings and apps, and sign in with this password.")
        : p->own ? g_strdup("Your login password also unlocks the screen and your saved passwords.")
                 : g_strdup_printf("%s signs in with this password from now on. Their saved passwords in the "
                                   "keyring stay locked with the old one.", display_name(u));
    GtkWidget *hint = gtk_label_new(about);
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 46);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "fg-detail");
    gtk_box_pack_start(GTK_BOX(words), hint, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(top), words, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), top, FALSE, FALSE, 0);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 9);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_widget_set_margin_top(grid, 6);
    int row = 0;
    if (adding) {
        p->full_name = field(grid, row++, "Full name", FALSE);
        gtk_entry_set_placeholder_text(GTK_ENTRY(p->full_name), "Robin Lee");
        p->user_name = field(grid, row++, "User name", FALSE);
        gtk_entry_set_max_length(GTK_ENTRY(p->user_name), 32);
        GtkWidget *type_label = gtk_label_new("Account type");
        gtk_label_set_xalign(GTK_LABEL(type_label), 1);
        gtk_style_context_add_class(gtk_widget_get_style_context(type_label), "fg-field-label");
        gtk_grid_attach(GTK_GRID(grid), type_label, 0, row, 1, 1);
        GtkWidget *segmented = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(segmented), "linked");
        gtk_style_context_add_class(gtk_widget_get_style_context(segmented), "fg-segmented");
        GtkWidget *standard = gtk_radio_button_new_with_label(NULL, "Standard");
        p->admin = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(standard), "Administrator");
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(standard), FALSE);
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(p->admin), FALSE);
        gtk_box_pack_start(GTK_BOX(segmented), standard, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(segmented), p->admin, TRUE, TRUE, 0);
        gtk_widget_set_halign(segmented, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), segmented, 1, row++, 1, 1);
        g_signal_connect(p->full_name, "changed", G_CALLBACK(full_name_changed), p);
        g_signal_connect(p->user_name, "changed", G_CALLBACK(user_name_changed), p);
    }
    if (p->own) p->current = field(grid, row++, "Current password", TRUE);
    p->fresh = field(grid, row++, adding ? "Password" : "New password", TRUE);
    p->verify = field(grid, row++, "Verify", TRUE);
    p->meter = gtk_level_bar_new_for_interval(0, 4);
    gtk_level_bar_set_mode(GTK_LEVEL_BAR(p->meter), GTK_LEVEL_BAR_MODE_DISCRETE);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p->meter), "weak", 1);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p->meter), "fair", 2);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p->meter), "good", 3);
    gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p->meter), "strong", 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->meter), "fg-strength");
    gtk_grid_attach(GTK_GRID(grid), p->meter, 1, row++, 1, 1);
    p->strength = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->strength), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->strength), "fg-detail");
    gtk_grid_attach(GTK_GRID(grid), p->strength, 1, row++, 1, 1);
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);

    p->error = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->error), 0);
    gtk_label_set_line_wrap(GTK_LABEL(p->error), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(p->error), 50);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->error), "fg-error");
    gtk_widget_set_no_show_all(p->error, TRUE);
    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    p->spinner = gtk_spinner_new();
    gtk_widget_set_no_show_all(p->spinner, TRUE);
    gtk_box_pack_start(GTK_BOX(status), p->spinner, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(status), p->error, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), status, FALSE, FALSE, 0);
    gtk_dialog_add_button(GTK_DIALOG(p->dialog), "Cancel", GTK_RESPONSE_CANCEL);
    p->ok = gtk_dialog_add_button(GTK_DIALOG(p->dialog), adding ? "Add Person" : p->own ? "Change Password" : "Set Password",
                                  GTK_RESPONSE_OK);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->ok), "suggested-action");
    gtk_dialog_set_default_response(GTK_DIALOG(p->dialog), GTK_RESPONSE_OK);
    gtk_widget_set_sensitive(p->ok, FALSE);
    if (p->current) g_signal_connect(p->current, "changed", G_CALLBACK(pw_changed), p);
    g_signal_connect(p->fresh, "changed", G_CALLBACK(pw_changed), p);
    g_signal_connect(p->verify, "changed", G_CALLBACK(pw_changed), p);
    g_signal_connect(p->dialog, "response", G_CALLBACK(pw_response), p);
    gtk_widget_show_all(p->dialog);
}

static void change_password(GtkButton *button, gpointer data) {
    (void)button;
    User *u = find_path(data);
    if (u) password_dialog(u, FALSE);
}

static void add_clicked(GtkButton *button, gpointer data) {
    (void)button; (void)data;
    password_dialog(NULL, TRUE);
}

/* ---- removing someone ---- */

static void removed(GVariant *reply, gpointer data) {
    (void)data;
    if (!reply) return;
    g_clear_pointer(&shown, g_free);
    loaded = FALSE;
    fg_refresh_later();
}

static void remove_clicked(GtkButton *button, gpointer data) {
    (void)button;
    User *u = find_path(data);
    if (!u) return;
    GtkWidget *alert = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE,
                                              "Remove %s?", display_name(u));
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(alert),
        "%s will no longer be able to log in. Their home folder can be kept for an administrator to look through, "
        "or deleted with all their files, which cannot be undone.",
        display_name(u));
    gtk_dialog_add_button(GTK_DIALOG(alert), "Cancel", GTK_RESPONSE_CANCEL);
    gtk_dialog_add_button(GTK_DIALOG(alert), "Keep Files", 1);
    GtkWidget *delete = gtk_dialog_add_button(GTK_DIALOG(alert), "Delete Files", 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(delete), "destructive-action");
    gtk_dialog_set_default_response(GTK_DIALOG(alert), GTK_RESPONSE_CANCEL);
    int answer = gtk_dialog_run(GTK_DIALOG(alert));
    gtk_widget_destroy(alert);
    if (answer != 1 && answer != 2) return;
    change(ACCOUNTS_PATH, "DeleteUser", g_variant_new("(xb)", (gint64)u->uid, answer == 2), "The account", removed,
           NULL);
}

/* ---- the page ---- */

static void back_to_list(void) {
    g_clear_pointer(&shown, g_free);
}

static void open_person(GtkButton *button, gpointer data) {
    (void)button;
    g_free(shown);
    shown = g_strdup(data);
    fg_rebuild();
}

static void account_rows(GtkWidget *body, User *u, gboolean admin) {
    gboolean own = u->uid == getuid();
    GtkWidget *group = fg_group(body, own ? "Your account" : "Account");
    if (own || admin) fg_row(group, "Full name", NULL, name_entry(u));
    else {
        GtkWidget *value = gtk_label_new(display_name(u));
        gtk_style_context_add_class(gtk_widget_get_style_context(value), "fg-value");
        fg_row(group, "Full name", NULL, value);
    }
    if (own || admin) {
        GtkWidget *button = gtk_button_new_with_label(own ? "Change…" : "Set…");
        g_signal_connect_data(button, "clicked", G_CALLBACK(change_password), g_strdup(u->path),
                              (GClosureNotify)(void (*)(void))g_free, 0);
        fg_row(group, "Password", own ? "Also unlocks the screen and your keyring." : NULL, button);
    }
    const char *detail;
    GtkWidget *type = type_control(u, admin, &detail);
    fg_row(group, "Account type", detail, type);
    if (own || admin) {
        GtkWidget *toggle = autologin_switch(u);
        fg_row(group, "Log in automatically", autologin_detail(u), toggle);
    }
}

static void person_page(GtkWidget *body, User *u) {
    gboolean admin = is_admin();
    fg_detail_header(display_name(u), back_to_list);
    hero(body, u, admin);
    account_rows(body, u, admin);
    if (!admin) return;
    GtkWidget *group = fg_group(body, "Remove");
    GtkWidget *button = gtk_button_new_with_label("Remove…");
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "destructive-action");
    g_signal_connect_data(button, "clicked", G_CALLBACK(remove_clicked), g_strdup(u->path),
                          (GClosureNotify)(void (*)(void))g_free, 0);
    gtk_widget_set_sensitive(button, !u->logged_in);
    fg_row(group, "Remove this person",
           u->logged_in ? "They are logged in now. They need to log out before their account can be removed."
                        : "Their files can be kept or deleted.",
           button);
}

static void unavailable(GtkWidget *body) {
    GtkWidget *group = fg_group(body, "Users");
    fg_row(group, "AccountsService is not running",
           "Pictures, names, passwords and other people's accounts are managed through it. Install the "
           "accountsservice package, then open this page again.",
           NULL);
}

void fg_users_page(GtkWidget *body) {
    load();
    if (!available) {
        unavailable(body);
        return;
    }
    building = TRUE;
    User *self = me();
    User *person = fg_indexing() ? NULL : find_path(shown);
    if (person && person != self) {
        person_page(body, person);
        building = FALSE;
        return;
    }
    g_clear_pointer(&shown, g_free);
    gboolean admin = is_admin();
    if (self) {
        hero(body, self, TRUE);
        account_rows(body, self, admin);
    }
    GtkWidget *group = fg_group(body, "Other people");
    guint others = 0;
    for (guint i = 0; i < people->len; i++) {
        User *u = people->pdata[i];
        if (u == self) continue;
        others++;
        GtkWidget *avatar = fg_avatar_new(32);
        fg_avatar_set(avatar, u->icon, display_name(u));
        g_autofree char *detail = g_strdup_printf("%s%s%s", type_name(u->type), u->logged_in ? " · Logged in" : "",
                                                  u->locked ? " · Disabled" : "");
        GtkWidget *row = fg_icon_row(group, avatar, display_name(u), detail, fg_chevron(), TRUE);
        g_signal_connect_data(row, "clicked", G_CALLBACK(open_person), g_strdup(u->path),
                              (GClosureNotify)(void (*)(void))g_free, 0);
    }
    if (admin) {
        GtkWidget *row = fg_icon_row(group, fg_tile("list-add-symbolic", "active"), "Add Person…",
                                     "A separate account with its own files and settings.", NULL, TRUE);
        g_signal_connect(row, "clicked", G_CALLBACK(add_clicked), NULL);
    } else if (!others) {
        fg_row(group, "Nobody else uses this computer", "An administrator can add people here.", NULL);
    } else {
        fg_row(group, "Only administrators can add or remove people", NULL, NULL);
    }
    building = FALSE;
}

GtkWidget *fg_users_sidebar_line(void) {
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    side_avatar = fg_avatar_new(36);
    gtk_box_pack_start(GTK_BOX(line), side_avatar, FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    side_name = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(side_name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(side_name), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(side_name), "fg-sidebar-profile-name");
    gtk_box_pack_start(GTK_BOX(labels), side_name, FALSE, FALSE, 0);
    GtkWidget *detail = gtk_label_new("Users & Password");
    gtk_label_set_xalign(GTK_LABEL(detail), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(detail), "fg-sidebar-profile-detail");
    gtk_box_pack_start(GTK_BOX(labels), detail, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    /* Watch for a new picture or name without waiting on AccountsService at startup. */
    if (!sys) sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    watch();
    update_sidebar();
    return line;
}
