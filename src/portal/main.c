/* xdg-desktop-portal-stillo: Stillo's GlobalShortcuts portal backend (Wayland sessions).
 *
 * Apps such as Discord ask through org.freedesktop.portal.GlobalShortcuts for a shortcut that works while
 * another app has the focus, like push to talk. The first time, this asks the person whether the app may use
 * it; the answer is kept in ~/.config/stillo/app-shortcuts.ini, where Settings > Keyboard can turn it off or
 * forget it. Allowed shortcuts are handed to the compositor over stillo-global-shortcuts-v1, which tells only
 * when such a combination goes down and comes up; the app never sees any other key, and the focused app still
 * gets the keys. */
#include "app-shortcuts.h"
#include "stillo-global-shortcuts-v1-client-protocol.h"
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#define BUS_NAME "org.freedesktop.impl.portal.desktop.stillo"
#define OBJECT_PATH "/org/freedesktop/portal/desktop"
#define IFACE "org.freedesktop.impl.portal.GlobalShortcuts"

enum { RESPONSE_OK = 0, RESPONSE_CANCELLED = 1, RESPONSE_OTHER = 2 };

typedef struct Session Session;
typedef struct {
    Session *session;
    char *id, *description, *trigger;
    guint32 wl_id; /* registered with the compositor while non-zero */
} Shortcut;

struct Session {
    char *path, *app, *app_name;
    GPtrArray *shortcuts; /* Shortcut*, the bound ones */
    guint registration;
    gboolean has_bound;
    GString *last_sent;   /* what ShortcutsChanged last reported, to tell real changes */
};

typedef struct {
    GDBusMethodInvocation *invocation;
    Session *session;
    GPtrArray *wanted; /* Shortcut* from the request, not yet the session's */
    GPtrArray *asked;  /* the ones the dialog asks about (borrowed) */
    char *handle;
    guint registration;
    GtkWidget *dialog;
} Pending;

static void finish_bind(Pending *p, guint response);

static GDBusConnection *bus;
static GHashTable *sessions; /* path → Session* */
static GHashTable *wl_ids;   /* wl id → Shortcut* */
static GHashTable *pendings; /* request handle → Pending*, while the person is asked */
static guint32 next_wl_id = 1;
static GKeyFile *store;
static gboolean have_gtk;
static GDBusNodeInfo *introspection;
static struct {
    struct wl_display *display;
    struct stillo_global_shortcuts_v1 *keys;
} wl;

static const char xml[] =
    "<node>"
    " <interface name='org.freedesktop.impl.portal.GlobalShortcuts'>"
    "  <method name='CreateSession'>"
    "   <arg type='o' name='handle' direction='in'/><arg type='o' name='session_handle' direction='in'/>"
    "   <arg type='s' name='app_id' direction='in'/><arg type='a{sv}' name='options' direction='in'/>"
    "   <arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/>"
    "  </method>"
    "  <method name='BindShortcuts'>"
    "   <arg type='o' name='handle' direction='in'/><arg type='o' name='session_handle' direction='in'/>"
    "   <arg type='a(sa{sv})' name='shortcuts' direction='in'/><arg type='s' name='parent_window' direction='in'/>"
    "   <arg type='a{sv}' name='options' direction='in'/>"
    "   <arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/>"
    "  </method>"
    "  <method name='ListShortcuts'>"
    "   <arg type='o' name='handle' direction='in'/><arg type='o' name='session_handle' direction='in'/>"
    "   <arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/>"
    "  </method>"
    "  <method name='ConfigureShortcuts'>"
    "   <arg type='o' name='session_handle' direction='in'/><arg type='s' name='parent_window' direction='in'/>"
    "   <arg type='a{sv}' name='options' direction='in'/>"
    "  </method>"
    "  <signal name='Activated'><arg type='o' name='session_handle'/><arg type='s' name='shortcut_id'/>"
    "   <arg type='t' name='timestamp'/><arg type='a{sv}' name='options'/></signal>"
    "  <signal name='Deactivated'><arg type='o' name='session_handle'/><arg type='s' name='shortcut_id'/>"
    "   <arg type='t' name='timestamp'/><arg type='a{sv}' name='options'/></signal>"
    "  <signal name='ShortcutsChanged'><arg type='o' name='session_handle'/>"
    "   <arg type='a(sa{sv})' name='shortcuts'/></signal>"
    "  <property name='version' type='u' access='read'/>"
    " </interface>"
    " <interface name='org.freedesktop.impl.portal.Session'>"
    "  <method name='Close'/>"
    "  <signal name='Closed'/>"
    "  <property name='version' type='u' access='read'/>"
    " </interface>"
    " <interface name='org.freedesktop.impl.portal.Request'>"
    "  <method name='Close'/>"
    " </interface>"
    "</node>";

/* ---- the store ---- */

static char *group_name(const char *app, const char *id) {
    return g_strdup_printf("%s/%s", app, id);
}

static gboolean stored_allowed(const Shortcut *s) {
    g_autofree char *group = group_name(s->session->app, s->id);
    return g_key_file_get_boolean(store, group, "allowed", NULL);
}

/* What the app asked for before, if anything: the dialog shows again only for a new shortcut or key. */
static gboolean already_answered(const Shortcut *s) {
    g_autofree char *group = group_name(s->session->app, s->id);
    if (!g_key_file_has_group(store, group) || !g_key_file_has_key(store, group, "allowed", NULL)) return FALSE;
    g_autofree char *trigger = g_key_file_get_string(store, group, "trigger", NULL);
    return g_strcmp0(trigger ? trigger : "", s->trigger ? s->trigger : "") == 0;
}

static void remember(const Shortcut *s, gboolean allowed) {
    g_autofree char *group = group_name(s->session->app, s->id);
    g_key_file_set_string(store, group, "app", s->session->app);
    g_key_file_set_string(store, group, "app-name", s->session->app_name);
    g_key_file_set_string(store, group, "description", s->description ? s->description : s->id);
    g_key_file_set_string(store, group, "trigger", s->trigger ? s->trigger : "");
    g_key_file_set_boolean(store, group, "allowed", allowed);
}

/* ---- the compositor ---- */

static void wl_flush(void) {
    if (wl.display) wl_display_flush(wl.display);
}

static void unregister(Shortcut *s) {
    if (!s->wl_id) return;
    if (wl.keys) stillo_global_shortcuts_v1_remove(wl.keys, s->wl_id);
    g_hash_table_remove(wl_ids, GUINT_TO_POINTER(s->wl_id));
    s->wl_id = 0;
}

static void enroll(Shortcut *s) {
    guint32 sym, mods;
    if (s->wl_id || !wl.keys || !fg_shortcut_parse(s->trigger, &sym, &mods)) return;
    s->wl_id = next_wl_id++;
    g_hash_table_insert(wl_ids, GUINT_TO_POINTER(s->wl_id), s);
    stillo_global_shortcuts_v1_add(wl.keys, s->wl_id, sym, mods);
}

static void emit(const char *signal, guint32 id, guint32 time) {
    Shortcut *s = g_hash_table_lookup(wl_ids, GUINT_TO_POINTER(id));
    if (!s) return;
    g_dbus_connection_emit_signal(bus, NULL, OBJECT_PATH, IFACE, signal,
                                  g_variant_new("(ost@a{sv})", s->session->path, s->id, (guint64)time,
                                                g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
                                  NULL);
}

static void key_pressed(void *data, struct stillo_global_shortcuts_v1 *keys, uint32_t id, uint32_t time) {
    (void)data, (void)keys;
    emit("Activated", id, time);
}

static void key_released(void *data, struct stillo_global_shortcuts_v1 *keys, uint32_t id, uint32_t time) {
    (void)data, (void)keys;
    emit("Deactivated", id, time);
}

static const struct stillo_global_shortcuts_v1_listener keys_listener = {key_pressed, key_released};

static void global_added(void *data, struct wl_registry *registry, uint32_t name, const char *interface,
                         uint32_t version) {
    (void)data, (void)version;
    if (strcmp(interface, stillo_global_shortcuts_v1_interface.name) == 0 && !wl.keys) {
        wl.keys = wl_registry_bind(registry, name, &stillo_global_shortcuts_v1_interface, 1);
        stillo_global_shortcuts_v1_add_listener(wl.keys, &keys_listener, NULL);
    }
}

static void global_removed(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data, (void)registry, (void)name;
}

static const struct wl_registry_listener registry_listener = {global_added, global_removed};

static gboolean wl_readable(int fd, GIOCondition condition, gpointer data) {
    (void)fd, (void)data;
    if ((condition & (G_IO_HUP | G_IO_ERR)) || wl_display_dispatch(wl.display) < 0) {
        g_message("The compositor went away");
        exit(0);
    }
    return G_SOURCE_CONTINUE;
}

static void wl_connect(void) {
    wl.display = wl_display_connect(NULL);
    if (!wl.display) {
        g_warning("No Wayland display: app shortcuts will be listed but never reported");
        return;
    }
    struct wl_registry *registry = wl_display_get_registry(wl.display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(wl.display);
    if (!wl.keys) g_warning("The compositor offers no stillo_global_shortcuts_v1: is this a Stillo Wayland session?");
    g_unix_fd_add(wl_display_get_fd(wl.display), G_IO_IN | G_IO_HUP | G_IO_ERR, wl_readable, NULL);
}

/* ---- sessions ---- */

static void shortcut_free(gpointer data) {
    Shortcut *s = data;
    unregister(s);
    g_free(s->id);
    g_free(s->description);
    g_free(s->trigger);
    g_free(s);
}

static GVariant *describe(GPtrArray *shortcuts, gboolean only_allowed) {
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(sa{sv})"));
    for (guint i = 0; i < shortcuts->len; ++i) {
        Shortcut *s = shortcuts->pdata[i];
        if (only_allowed && !stored_allowed(s)) continue;
        GVariantBuilder props;
        g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&props, "{sv}", "description",
                              g_variant_new_string(s->description ? s->description : s->id));
        g_autofree char *label = fg_shortcut_label(s->trigger);
        g_variant_builder_add(&props, "{sv}", "trigger_description", g_variant_new_string(label ? label : ""));
        g_variant_builder_add(&list, "(s@a{sv})", s->id, g_variant_builder_end(&props));
    }
    return g_variant_builder_end(&list);
}

/* Registers what the store allows and drops the rest; tells the app when that changed. */
static void apply(Session *session, gboolean announce) {
    for (guint i = 0; i < session->shortcuts->len; ++i) {
        Shortcut *s = session->shortcuts->pdata[i];
        if (stored_allowed(s)) enroll(s);
        else unregister(s);
    }
    wl_flush();
    GVariant *now = g_variant_ref_sink(describe(session->shortcuts, TRUE));
    g_autofree char *text = g_variant_print(now, FALSE);
    if (announce && session->last_sent && strcmp(session->last_sent->str, text) != 0)
        g_dbus_connection_emit_signal(bus, NULL, OBJECT_PATH, IFACE, "ShortcutsChanged",
                                      g_variant_new("(o@a(sa{sv}))", session->path, now), NULL);
    if (!session->last_sent) session->last_sent = g_string_new(NULL);
    g_string_assign(session->last_sent, text);
    g_variant_unref(now);
}

static void session_free(gpointer data) {
    Session *session = data;
    if (session->registration) g_dbus_connection_unregister_object(bus, session->registration);
    g_ptr_array_unref(session->shortcuts);
    if (session->last_sent) g_string_free(session->last_sent, TRUE);
    g_free(session->path);
    g_free(session->app);
    g_free(session->app_name);
    g_free(session);
}

static GVariant *get_version(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                             const char *property, GError **error, gpointer data) {
    (void)c, (void)sender, (void)path, (void)property, (void)error, (void)data;
    return g_variant_new_uint32(g_str_equal(iface, IFACE) ? 2 : 1);
}

static void session_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                         const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
    (void)c, (void)sender, (void)iface, (void)params, (void)data;
    if (g_str_equal(method, "Close")) {
        Session *session = g_hash_table_lookup(sessions, path);
        GHashTableIter iter;
        gpointer value;
        gboolean again = TRUE;
        while (session && again) { /* finish_bind removes from the table, so look again after each */
            again = FALSE;
            g_hash_table_iter_init(&iter, pendings);
            while (g_hash_table_iter_next(&iter, NULL, &value))
                if (((Pending *)value)->session == session) {
                    finish_bind(value, RESPONSE_OTHER);
                    again = TRUE;
                    break;
                }
        }
        g_hash_table_remove(sessions, path);
        wl_flush();
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static const GDBusInterfaceVTable session_vtable = {session_call, get_version, NULL, {0}};

/* The request handle names the app's own bus connection: /org/freedesktop/portal/desktop/request/1_53/TOKEN. */
static char *caller_program(const char *handle) {
    const char *prefix = "/org/freedesktop/portal/desktop/request/";
    if (!g_str_has_prefix(handle, prefix)) return NULL;
    g_autofree char *rest = g_strdup(handle + strlen(prefix));
    char *slash = strchr(rest, '/');
    if (!slash) return NULL;
    *slash = '\0';
    g_strdelimit(rest, "_", '.');
    g_autofree char *unique = g_strconcat(":", rest, NULL);
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixProcessID",
        g_variant_new("(s)", unique), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!reply) return NULL;
    guint32 pid;
    g_variant_get(reply, "(u)", &pid);
    g_autofree char *link = g_strdup_printf("/proc/%u/exe", pid);
    g_autofree char *exe = g_file_read_link(link, NULL);
    if (!exe) {
        g_autofree char *comm_path = g_strdup_printf("/proc/%u/comm", pid);
        char *comm = NULL;
        if (!g_file_get_contents(comm_path, &comm, NULL, NULL)) return NULL;
        return g_strstrip(comm);
    }
    return g_path_get_basename(exe);
}

static char *app_display_name(const char *app) {
    const char *tries[] = {app, NULL};
    g_autofree char *lower = g_ascii_strdown(app, -1);
    tries[1] = lower;
    for (guint i = 0; i < G_N_ELEMENTS(tries); ++i) {
        g_autofree char *id = g_strconcat(tries[i], ".desktop", NULL);
        g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(id);
        if (info) return g_strdup(g_app_info_get_name(G_APP_INFO(info)));
    }
    /* org.example.App → App; discord → Discord */
    const char *dot = strrchr(app, '.');
    g_autofree char *base = g_strdup(dot && dot[1] ? dot + 1 : app);
    if (base[0]) base[0] = g_ascii_toupper(base[0]);
    return g_steal_pointer(&base);
}

static void create_session(GDBusMethodInvocation *invocation, GVariant *params) {
    const char *handle, *session_handle, *app_id;
    g_autoptr(GVariant) options = NULL;
    g_variant_get(params, "(&o&o&s@a{sv})", &handle, &session_handle, &app_id, &options);
    Session *session = g_new0(Session, 1);
    session->path = g_strdup(session_handle);
    session->app = *app_id ? g_strdup(app_id) : caller_program(handle);
    if (!session->app || !*session->app || strchr(session->app, '/') || strchr(session->app, '[') ||
        strchr(session->app, ']')) {
        g_free(session->app);
        session->app = g_strdup("unknown-app");
    }
    /* A program name such as Discord is kept in lower case, as desktop file names are. */
    if (!*app_id) {
        char *lower = g_ascii_strdown(session->app, -1);
        g_free(session->app);
        session->app = lower;
    }
    session->app_name = app_display_name(session->app);
    session->shortcuts = g_ptr_array_new_with_free_func(shortcut_free);
    g_autoptr(GError) error = NULL;
    session->registration = g_dbus_connection_register_object(bus, session_handle,
                                                              g_dbus_node_info_lookup_interface(introspection,
                                                                  "org.freedesktop.impl.portal.Session"),
                                                              &session_vtable, NULL, NULL, &error);
    if (!session->registration) {
        g_warning("Could not export session %s: %s", session_handle, error->message);
        session_free(session);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(u@a{sv})", RESPONSE_OTHER,
                                                                         g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
        return;
    }
    g_hash_table_replace(sessions, session->path, session);
    g_message("Session for %s (%s)", session->app, session->app_name);
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(u@a{sv})", RESPONSE_OK,
                                                                     g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
}

/* ---- binding, and asking the person ---- */

static void pending_free(Pending *p) {
    if (p->registration) g_dbus_connection_unregister_object(bus, p->registration);
    if (p->dialog) gtk_widget_destroy(p->dialog);
    g_ptr_array_unref(p->wanted);
    if (p->asked) g_ptr_array_unref(p->asked);
    g_free(p->handle);
    g_free(p);
}


static void finish_bind(Pending *p, guint response) {
    Session *session = p->session; /* closing a session ends its pending requests first */
    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
    if (response == RESPONSE_OK) {
        /* The new list replaces what the session had. */
        g_ptr_array_set_size(session->shortcuts, 0);
        for (guint i = 0; i < p->wanted->len; ++i) g_ptr_array_add(session->shortcuts, p->wanted->pdata[i]);
        g_ptr_array_set_free_func(p->wanted, NULL);
        g_ptr_array_set_size(p->wanted, 0);
        g_ptr_array_set_free_func(p->wanted, shortcut_free);
        session->has_bound = TRUE;
        apply(session, FALSE);
        g_variant_builder_add(&results, "{sv}", "shortcuts", describe(session->shortcuts, TRUE));
    }
    g_dbus_method_invocation_return_value(p->invocation, g_variant_new("(ua{sv})", response, &results));
    p->invocation = NULL;
    g_hash_table_remove(pendings, p->handle);
}

static void request_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                         const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
    (void)c, (void)sender, (void)iface, (void)params, (void)data;
    g_dbus_method_invocation_return_value(invocation, NULL);
    Pending *p = g_hash_table_lookup(pendings, path);
    if (p && g_str_equal(method, "Close")) finish_bind(p, RESPONSE_CANCELLED);
}

static const GDBusInterfaceVTable request_vtable = {request_call, NULL, NULL, {0}};

static void answered(GtkDialog *dialog, int response, gpointer data) {
    (void)dialog;
    Pending *p = data;
    gboolean allowed = response == GTK_RESPONSE_ACCEPT;
    /* Closing the window decides nothing: the app may ask again next time. */
    if (response == GTK_RESPONSE_ACCEPT || response == GTK_RESPONSE_REJECT) {
        for (guint i = 0; i < p->asked->len; ++i) remember(p->asked->pdata[i], allowed);
        fg_app_shortcuts_save(store);
    }
    gtk_widget_destroy(p->dialog);
    p->dialog = NULL;
    g_message("%s %s", p->session->app, allowed ? "allowed" : "refused");
    finish_bind(p, allowed || p->asked->len < p->wanted->len ? RESPONSE_OK : RESPONSE_CANCELLED);
}

static const char dialog_css[] =
    ".stillo-shortcuts { font-family: Inter, 'Inter Variable', sans-serif; }"
    ".stillo-shortcuts .ss-title { font-size: 16px; font-weight: 700; }"
    ".stillo-shortcuts .ss-lead { opacity: 0.72; font-size: 12.5px; }"
    ".stillo-shortcuts .ss-card { border-radius: 10px; padding: 10px 12px;"
    "  background-color: alpha(currentColor, 0.06); }"
    ".stillo-shortcuts .ss-key { font-weight: 600; border-radius: 6px; padding: 2px 8px;"
    "  background-color: alpha(currentColor, 0.10); }"
    ".stillo-shortcuts .ss-actions button { min-width: 108px; padding: 6px 14px; border-radius: 8px; }";

static void ask(Pending *p) {
    static gboolean styled;
    if (!styled) {
        GtkCssProvider *provider = gtk_css_provider_new();
        gtk_css_provider_load_from_data(provider, dialog_css, -1, NULL);
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        styled = TRUE;
    }
    const char *name = p->session->app_name;
    g_autofree char *window_title = g_strdup_printf("%s shortcuts", name);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(window_title, NULL, GTK_DIALOG_MODAL, "Don't Allow",
                                                    GTK_RESPONSE_REJECT, "Allow", GTK_RESPONSE_ACCEPT, NULL);
    p->dialog = dialog;
    gtk_style_context_add_class(gtk_widget_get_style_context(dialog), "stillo-shortcuts");
    gtk_window_set_keep_above(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 420, -1);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    GtkWidget *allow = gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_style_context_add_class(gtk_widget_get_style_context(allow), "suggested-action");
    gtk_style_context_add_class(gtk_widget_get_style_context(gtk_widget_get_parent(allow)), "ss-actions");
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_box_set_spacing(GTK_BOX(box), 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 20);
    GtkWidget *icon = NULL;
    g_autofree char *desktop_id = g_strconcat(p->session->app, ".desktop", NULL);
    g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(desktop_id);
    if (info && g_app_info_get_icon(G_APP_INFO(info)))
        icon = gtk_image_new_from_gicon(g_app_info_get_icon(G_APP_INFO(info)), GTK_ICON_SIZE_DIALOG);
    if (icon) {
        gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
        gtk_box_pack_start(GTK_BOX(box), icon, FALSE, FALSE, 0);
    }
    g_autofree char *title_text = g_strdup_printf(p->asked->len == 1 ? "Let %s use this shortcut in every app?"
                                                                     : "Let %s use these shortcuts in every app?", name);
    GtkWidget *title = gtk_label_new(title_text);
    gtk_label_set_line_wrap(GTK_LABEL(title), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(title), 40);
    gtk_label_set_justify(GTK_LABEL(title), GTK_JUSTIFY_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "ss-title");
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "ss-card");
    for (guint i = 0; i < p->asked->len; ++i) {
        Shortcut *s = p->asked->pdata[i];
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        GtkWidget *what = gtk_label_new(s->description && *s->description ? s->description : s->id);
        gtk_label_set_xalign(GTK_LABEL(what), 0);
        gtk_label_set_ellipsize(GTK_LABEL(what), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(row), what, TRUE, TRUE, 0);
        g_autofree char *label = fg_shortcut_label(s->trigger);
        GtkWidget *key = gtk_label_new(label ? label : "No key yet");
        gtk_style_context_add_class(gtk_widget_get_style_context(key), "ss-key");
        gtk_box_pack_end(GTK_BOX(row), key, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);
    g_autofree char *lead_text = g_strdup_printf(
        "%s will learn only when you press and release %s, nothing else you type. The keys keep working in the "
        "app you are using. You can turn this off in Settings > Keyboard.",
        name, p->asked->len == 1 ? "this shortcut" : "these shortcuts");
    GtkWidget *lead = gtk_label_new(lead_text);
    gtk_label_set_line_wrap(GTK_LABEL(lead), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(lead), 46);
    gtk_label_set_justify(GTK_LABEL(lead), GTK_JUSTIFY_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(lead), "ss-lead");
    gtk_box_pack_start(GTK_BOX(box), lead, FALSE, FALSE, 0);
    g_signal_connect(dialog, "response", G_CALLBACK(answered), p);
    gtk_widget_show_all(dialog);
    gtk_window_present(GTK_WINDOW(dialog));
}

static void bind_shortcuts(GDBusMethodInvocation *invocation, GVariant *params) {
    const char *handle, *session_handle, *parent;
    g_autoptr(GVariant) list = NULL, options = NULL;
    g_variant_get(params, "(&o&o@a(sa{sv})&s@a{sv})", &handle, &session_handle, &list, &parent, &options);
    Session *session = g_hash_table_lookup(sessions, session_handle);
    if (!session) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.portal.Error.NotFound", "No such session");
        return;
    }
    Pending *p = g_new0(Pending, 1);
    p->invocation = invocation;
    p->session = session;
    p->handle = g_strdup(handle);
    p->wanted = g_ptr_array_new_with_free_func(shortcut_free);
    p->asked = g_ptr_array_new();
    GVariantIter iter;
    const char *id;
    GVariant *props;
    g_variant_iter_init(&iter, list);
    while (g_variant_iter_loop(&iter, "(&s@a{sv})", &id, &props)) {
        if (!*id || strchr(id, '[') || strchr(id, ']')) continue;
        Shortcut *s = g_new0(Shortcut, 1);
        s->session = session;
        s->id = g_strdup(id);
        g_variant_lookup(props, "description", "s", &s->description);
        g_variant_lookup(props, "preferred_trigger", "s", &s->trigger);
        /* A key the person allowed before stays, even when the app now leaves the trigger out. */
        g_autofree char *group = group_name(session->app, id);
        if (!s->trigger || !*s->trigger) {
            g_free(s->trigger);
            s->trigger = g_key_file_get_string(store, group, "trigger", NULL);
        }
        g_ptr_array_add(p->wanted, s);
        if (!already_answered(s)) g_ptr_array_add(p->asked, s);
        else remember(s, stored_allowed(s)); /* refreshes the name and description */
    }
    g_hash_table_replace(pendings, p->handle, p);
    if (p->asked->len == 0) {
        fg_app_shortcuts_save(store);
        finish_bind(p, RESPONSE_OK);
        return;
    }
    if (!have_gtk) { /* nobody to ask: refuse what is new */
        g_warning("Cannot ask about %s's shortcuts without a display", session->app);
        finish_bind(p, RESPONSE_CANCELLED);
        return;
    }
    g_autoptr(GError) error = NULL;
    p->registration = g_dbus_connection_register_object(
        bus, handle, g_dbus_node_info_lookup_interface(introspection, "org.freedesktop.impl.portal.Request"),
        &request_vtable, NULL, NULL, &error);
    ask(p);
}

static void list_shortcuts(GDBusMethodInvocation *invocation, GVariant *params) {
    const char *handle, *session_handle;
    g_variant_get(params, "(&o&o)", &handle, &session_handle);
    Session *session = g_hash_table_lookup(sessions, session_handle);
    GVariantBuilder results;
    g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
    if (session) g_variant_builder_add(&results, "{sv}", "shortcuts", describe(session->shortcuts, TRUE));
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(ua{sv})", session ? RESPONSE_OK : RESPONSE_OTHER,
                                                                    &results));
}

static void configure_shortcuts(GDBusMethodInvocation *invocation) {
    const char *argv[] = {"stillo-settings", "--page", "keyboard", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        g_warning("Could not open Settings: %s", error->message);
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static void portal_call(GDBusConnection *c, const char *sender, const char *path, const char *iface,
                        const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
    (void)c, (void)sender, (void)path, (void)iface, (void)data;
    if (g_str_equal(method, "CreateSession")) create_session(invocation, params);
    else if (g_str_equal(method, "BindShortcuts")) bind_shortcuts(invocation, params);
    else if (g_str_equal(method, "ListShortcuts")) list_shortcuts(invocation, params);
    else if (g_str_equal(method, "ConfigureShortcuts")) configure_shortcuts(invocation);
    else g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.UnknownMethod", method);
}

static const GDBusInterfaceVTable portal_vtable = {portal_call, get_version, NULL, {0}};

/* Settings turned a shortcut off or on, or forgot it. */
static void store_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data) {
    (void)monitor, (void)file, (void)other, (void)data;
    if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_DELETED &&
        event != G_FILE_MONITOR_EVENT_CREATED && event != G_FILE_MONITOR_EVENT_RENAMED &&
        event != G_FILE_MONITOR_EVENT_MOVED_IN)
        return;
    g_key_file_unref(store);
    store = fg_app_shortcuts_load();
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (((Session *)value)->has_bound) apply(value, TRUE);
}

static void bus_acquired(GDBusConnection *connection, const char *name, gpointer data) {
    (void)name, (void)data;
    bus = connection;
    g_autoptr(GError) error = NULL;
    if (!g_dbus_connection_register_object(connection, OBJECT_PATH,
                                           g_dbus_node_info_lookup_interface(introspection, IFACE), &portal_vtable,
                                           NULL, NULL, &error))
        g_error("Could not export the portal: %s", error->message);
}

static void name_lost(GDBusConnection *connection, const char *name, gpointer data) {
    (void)connection, (void)data;
    g_warning("Lost the bus name %s (another backend runs?)", name);
    exit(1);
}

int main(int argc, char **argv) {
    g_set_prgname("xdg-desktop-portal-stillo");
    have_gtk = gtk_init_check(&argc, &argv);
    /* The question comes from the desktop: the top bar and dock show Settings for it. */
    if (have_gtk) {
        gdk_set_program_class("org.stillo.Settings");
        g_set_prgname("org.stillo.Settings"); /* GTK 3 names Wayland windows after it */
    }
    introspection = g_dbus_node_info_new_for_xml(xml, NULL);
    sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, session_free);
    pendings = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)pending_free);
    wl_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
    store = fg_app_shortcuts_load();
    g_autofree char *path = fg_app_shortcuts_path();
    g_autoptr(GFile) file = g_file_new_for_path(path);
    GFileMonitor *monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(store_changed), NULL);
    wl_connect();
    g_bus_own_name(G_BUS_TYPE_SESSION, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE, bus_acquired, NULL, name_lost, NULL,
                   NULL);
    if (have_gtk) gtk_main();
    else g_main_loop_run(g_main_loop_new(NULL, FALSE));
    return 0;
}
