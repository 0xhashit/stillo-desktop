#include "pinned-apps.h"

#define ALTS 5
static const char *const alternatives[][ALTS] = {
    {"thunar.desktop", "org.xfce.Thunar.desktop", "org.gnome.Nautilus.desktop", "org.stillo.Files.desktop", NULL},
    {"org.stillo.Terminal.desktop", "org.gnome.Terminal.desktop", "xterm.desktop", NULL},
    {"org.gnome.Epiphany.desktop", "firefox.desktop", "org.mozilla.firefox.desktop", "chromium.desktop", NULL},
    {"org.xfce.mousepad.desktop", "mousepad.desktop", "org.gnome.TextEditor.desktop", NULL},
    {"org.xfce.orage.desktop", "org.xfce.Orage.desktop", "orage.desktop", NULL},
};

static gboolean usable(GDesktopAppInfo *app) {
    if (!app || !g_app_info_should_show(G_APP_INFO(app))) return FALSE;
    if (g_desktop_app_info_get_boolean(app, "DBusActivatable")) return TRUE;
    const char *exe = g_app_info_get_executable(G_APP_INFO(app));
    g_autofree char *path = exe ? g_find_program_in_path(exe) : NULL;
    return path != NULL;
}

GDesktopAppInfo *fg_installed_app(const char *id) {
    GDesktopAppInfo *app = id ? g_desktop_app_info_new(id) : NULL;
    if (app && !usable(app)) g_clear_object(&app);
    return app;
}

static gboolean in_group(size_t i, const char *id) {
    for (size_t j = 0; j < ALTS && alternatives[i][j]; j++)
        if (g_str_equal(alternatives[i][j], id)) return TRUE;
    return FALSE;
}

GDesktopAppInfo *fg_resolve_pinned(const char *id) {
    if (!id) return NULL;
    /* The Files slot opens whichever file manager handles folders, when that is one of the group (Stillo Files once
     * the user picks it in Settings > Default Apps, otherwise the one they already use). */
    if (in_group(0, id)) {
        g_autoptr(GAppInfo) def = g_app_info_get_default_for_type("inode/directory", FALSE);
        const char *def_id = def ? g_app_info_get_id(def) : NULL;
        if (def_id && in_group(0, def_id)) {
            GDesktopAppInfo *app = fg_installed_app(def_id);
            if (app) return app;
        }
    }
    GDesktopAppInfo *app = fg_installed_app(id);
    if (app) return app;
    for (size_t i = 0; i < G_N_ELEMENTS(alternatives); i++) {
        if (!in_group(i, id)) continue;
        for (size_t j = 0; j < ALTS && alternatives[i][j] && !app; j++) app = fg_installed_app(alternatives[i][j]);
        if (app) return app;
    }
    return NULL;
}

gboolean fg_pinned_is_divider(const char *id) {
    return id && g_str_has_prefix(id, "divider:");
}

char *fg_pinned_new_divider(char **ids) {
    for (guint n = 1;; n++) {
        g_autofree char *id = g_strdup_printf("divider:%u", n);
        if (!ids || !g_strv_contains((const char *const *)ids, id)) return g_steal_pointer(&id);
    }
}
