// Accessibility for the shell: high contrast, opaque surfaces, larger shell text, the screen reader and
// locking before suspend. Styles are layered above the shell stylesheet, so the base look stays in main.c.
#include "shell.h"
#include <gio/gunixfdlist.h>
#include <unistd.h>

static GSettings *interface, *a11y, *apps, *desktop;
static GtkCssProvider *overrides;
static void (*restyle)(void);
static GDBusConnection *system_bus;
static int sleep_lock = -1;
static gboolean light_scheme;

static GSettings *optional_settings(const char *id, const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, key))
        return NULL;
    return g_settings_new_full(schema, NULL, NULL);
}

gboolean fg_access_high_contrast(void) {
    return a11y && g_settings_get_boolean(a11y, "high-contrast");
}

static gboolean opaque(void) {
    return fg_access_high_contrast() || (desktop && g_settings_get_boolean(desktop, "opaque-surfaces"));
}

double fg_access_text_scale(void) {
    return interface ? CLAMP(g_settings_get_double(interface, "text-scaling-factor"), 0.5, 3.0) : 1.0;
}

static void append_contrast(GString *css) {
    const char *ink = light_scheme ? "#000000" : "#ffffff";
    const char *paper = light_scheme ? "#ffffff" : "#000000";
    const char *mark = light_scheme ? "#1a3fbf" : "#ffd75e";
    const char *on_mark = light_scheme ? "#ffffff" : "#000000";
    g_string_append_printf(css,
        ".fg-bar,.fg-dock,.fg-launcher,.fg-surface button.fg-preview,.fg-launcher entry.search,"
        ".fg-light .fg-bar,.fg-light .fg-dock,.fg-light .fg-launcher,.fg-light button.fg-preview,"
        ".fg-light .fg-launcher entry.search {background:%s;background-image:none;color:%s;}"
        ".fg-dock,.fg-launcher,.fg-surface button.fg-preview,.fg-launcher entry.search,"
        ".fg-light .fg-dock,.fg-light .fg-launcher,.fg-light button.fg-preview {border:2px solid %s;}"
        ".fg-secondary,.fg-light .fg-secondary,.fg-window-section,.fg-light .fg-window-section,.fg-search-hint,"
        ".fg-preview-title {color:%s;text-shadow:none;}"
        ".fg-daily-app,.fg-light .fg-daily-app {background:transparent;border-color:%s;}"
        ".fg-surface button:hover,.fg-surface button:focus,.fg-app-tile:hover,.fg-app-tile:selected,"
        ".fg-light .fg-app-tile:hover,.fg-light .fg-app-tile:selected,.fg-launcher row:selected,"
        ".fg-launcher row:hover,.fg-surface button.fg-preview:hover,.fg-light button.fg-preview:hover "
        "{background:%s;color:%s;}"
        ".fg-app-tile:focus,.fg-surface button.fg-preview:focus,.fg-light .fg-app-tile:focus,"
        ".fg-light button.fg-preview:focus,.fg-launcher entry.search:focus "
        "{border:3px solid %s;box-shadow:none;outline:none;}",
        paper, ink, ink, ink, ink, mark, on_mark, mark);
}

static void append_opaque(GString *css) {
    g_string_append(css,
        ".fg-bar, .fg-dock, .fg-launcher {background-image:none;background:@stillo_bg;}"
        ".fg-surface button.fg-preview {background:@stillo_surface;}"
        ".fg-preview-title {background:@stillo_bg;}"
        ".fg-launcher entry.search {background:@stillo_view;}");
}

// The base stylesheet sizes shell labels in pixels, which the toolkit does not scale with the text factor.
static void append_text(GString *css, double scale) {
    static const struct {
        const char *selector;
        int size;
    } sizes[] = {{".fg-brand", 14}, {".fg-clock", 13}, {".fg-section-title", 12},
                 {".fg-library-title,.fg-window-section", 22}, {".fg-secondary", 12}, {".fg-app-tile label", 12},
                 {".fg-search-hint,.fg-launcher entry.search", 15}, {".fg-preview-title", 13}};
    for (gsize i = 0; i < G_N_ELEMENTS(sizes); ++i)
        g_string_append_printf(css, "%s {font-size:%dpx;}", sizes[i].selector, (int)(sizes[i].size * scale + 0.5));
}

static void apply(void) {
    g_autoptr(GString) css = g_string_new(NULL);
    double scale = fg_access_text_scale();
    if (fg_access_high_contrast())
        append_contrast(css);
    else if (opaque())
        append_opaque(css);
    if (scale < 0.99 || scale > 1.01)
        append_text(css, scale);
    gtk_css_provider_load_from_data(overrides, css->len ? css->str : "*{}", -1, NULL);
    /* The Xorg session's interface scale (Displays > Scale). Wayland scales each output in the
     * compositor, and Xwayland apps must not be scaled a second time. */
    gboolean x11 = desktop && g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "x11") == 0;
    double ui = x11 ? CLAMP(g_settings_get_double(desktop, "interface-scale"), 1.0, 3.0) : 1.0;
    int whole = (int)(ui + 0.01);
    fg_xsettings_set_scale(whole, x11 ? (int)(96 * 1024 * scale * ui / whole + 0.5) : 0);
    fg_xsettings_set_dpi((int)(96 * 1024 * scale * ui + 0.5));
}

static void screen_reader(void) {
    if (!apps || !g_settings_get_boolean(apps, "screen-reader-enabled"))
        return; // Orca watches this key and leaves on its own.
    g_autofree char *orca = g_find_program_in_path("orca");
    if (!orca) {
        g_message("Screen reader requested, but orca is not installed");
        return;
    }
    char *argv[] = {orca, "--replace", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, &error))
        g_warning("Could not start the screen reader: %s", error->message);
}

static void changed(GSettings *settings, const char *key, gpointer data) {
    (void)data;
    if (settings == apps) {
        screen_reader();
        return;
    }
    if (settings == interface && g_strcmp0(key, "color-scheme") == 0) {
        g_autofree char *scheme = g_settings_get_string(interface, key);
        light_scheme = g_str_equal(scheme, "prefer-light");
    }
    apply();
    if (settings == a11y && restyle)
        restyle(); // switches the application theme to or from high contrast
}

static void lock_now(void) {
    char *argv[] = {"stillo-core", "--lock", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        g_warning("Could not lock the session: %s", error->message);
}

static void take_sleep_lock(void) {
    if (!system_bus || sleep_lock >= 0)
        return;
    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync(system_bus,
        "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit",
        g_variant_new("(ssss)", "sleep", "Stillo", "Lock the screen before suspending", "delay"),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &fds, NULL, &error);
    if (!reply) {
        g_message("Cannot delay suspend to lock first: %s", error->message);
        return;
    }
    gint32 index;
    g_variant_get(reply, "(h)", &index);
    sleep_lock = g_unix_fd_list_get(fds, index, NULL);
}

static gboolean release_sleep_lock(gpointer data) {
    (void)data;
    if (sleep_lock >= 0)
        close(sleep_lock);
    sleep_lock = -1;
    return G_SOURCE_REMOVE;
}

static void prepare_for_sleep(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                              const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    gboolean going;
    g_variant_get(parameters, "(b)", &going);
    if (!going) {
        take_sleep_lock();
        return;
    }
    if (desktop && g_settings_get_boolean(desktop, "lock-on-suspend")) {
        lock_now();
        g_timeout_add(600, release_sleep_lock, NULL); // gives the locker time to cover the screen
    } else {
        release_sleep_lock(NULL);
    }
}

static void session_lock(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)parameters; (void)data;
    lock_now();
}

static void watch_logind(void) {
    g_autoptr(GError) error = NULL;
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!system_bus)
        return;
    g_dbus_connection_signal_subscribe(system_bus, "org.freedesktop.login1", "org.freedesktop.login1.Manager",
        "PrepareForSleep", "/org/freedesktop/login1", NULL, G_DBUS_SIGNAL_FLAGS_NONE, prepare_for_sleep, NULL, NULL);
    g_autoptr(GVariant) session = g_dbus_connection_call_sync(system_bus, "org.freedesktop.login1",
        "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "GetSessionByPID",
        g_variant_new("(u)", (guint32)getpid()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    if (session) {
        const char *object;
        g_variant_get(session, "(&o)", &object);
        // loginctl lock-session and lock-on-lid policies arrive as Lock on our own session.
        g_dbus_connection_signal_subscribe(system_bus, "org.freedesktop.login1", "org.freedesktop.login1.Session",
            "Lock", object, NULL, G_DBUS_SIGNAL_FLAGS_NONE, session_lock, NULL, NULL);
    }
    take_sleep_lock();
}

void fg_access_init(void (*restyle_shell)(void)) {
    restyle = restyle_shell;
    interface = optional_settings("org.gnome.desktop.interface", "text-scaling-factor");
    a11y = optional_settings("org.gnome.desktop.a11y.interface", "high-contrast");
    apps = optional_settings("org.gnome.desktop.a11y.applications", "screen-reader-enabled");
    desktop = optional_settings("org.stillo.desktop", "opaque-surfaces");
    if (interface) {
        g_autofree char *scheme = g_settings_get_string(interface, "color-scheme");
        light_scheme = g_str_equal(scheme, "prefer-light");
    }
    overrides = gtk_css_provider_new();
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(overrides),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    GSettings *watched[] = {interface, a11y, apps, desktop};
    for (gsize i = 0; i < G_N_ELEMENTS(watched); ++i) {
        if (watched[i])
            g_signal_connect(watched[i], "changed", G_CALLBACK(changed), NULL);
    }
    apply();
    screen_reader();
    if (fg_stillo_session())
        watch_logind();
}
