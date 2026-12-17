/* XKB options on Xorg. The Wayland compositor builds its keymap from org.gnome.desktop.input-sources, but on
 * Xorg the X server owns the keymap. This applies the setting's xkb-options (Settings > Keyboard's "Swap
 * Command and Option" among them) on top of the options the X server started with, and again whenever the
 * setting changes. setxkbmap keeps the server's layout and only replaces the options. */
#include "xkb-options.h"

#include <gio/gio.h>
#include <string.h>

static char **server_options; /* what the X server had before Stillo touched it */
static char *applied;         /* the list last given to setxkbmap */
static GSettings *settings;
static guint reapply_soon;

static char **query_server_options(void) {
    g_autofree char *out = NULL;
    const char *argv[] = {"setxkbmap", "-query", NULL};
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out,
                      NULL, NULL, NULL) || !out)
        return NULL;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        if (!g_str_has_prefix(line, "options:")) continue;
        g_autofree char *value = g_strstrip(g_strdup(line + strlen("options:")));
        /* The window manager may have restarted on an X server it already set up: the swap Settings manages is
         * not the server's own. */
        g_autoptr(GStrvBuilder) own = g_strv_builder_new();
        g_auto(GStrv) parts = g_strsplit(value, ",", -1);
        for (char **o = parts; *o; ++o)
            if (**o && !g_str_has_prefix(*o, "altwin:swap_")) g_strv_builder_add(own, *o);
        return g_strv_builder_end(own);
    }
    return g_new0(char *, 1);
}

static void add_unique(GPtrArray *list, const char *option) {
    if (!option || !*option) return;
    for (guint i = 0; i < list->len; ++i)
        if (strcmp(list->pdata[i], option) == 0) return;
    g_ptr_array_add(list, (gpointer)option);
}

static void apply(GSettings *settings, const char *key, gpointer data) {
    (void)data;
    if (key && strcmp(key, "xkb-options") != 0) return;
    g_auto(GStrv) wanted = g_settings_get_strv(settings, "xkb-options");
    g_autoptr(GPtrArray) list = g_ptr_array_new_null_terminated(8, NULL, TRUE);
    for (char **o = server_options; o && *o; ++o) add_unique(list, *o);
    for (char **o = wanted; *o; ++o) add_unique(list, *o);
    g_autofree char *joined = g_strjoinv(",", (char **)list->pdata);
    /* At login nothing is set: leave the X server's keymap alone. */
    if (!applied && !wanted[0]) {
        applied = g_steal_pointer(&joined);
        return;
    }
    if (applied && strcmp(applied, joined) == 0) return;
    const char *argv[] = {"setxkbmap", "-option", "", "-option", joined, NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL,
                       &error)) {
        g_warning("Keyboard options could not be applied: %s", error->message);
        return;
    }
    g_free(applied);
    applied = g_steal_pointer(&joined);
}

/* A keyboard plugged in after login starts with the X server's own keymap; setxkbmap gives it ours too. */
static gboolean reapply(gpointer data) {
    (void)data;
    reapply_soon = 0;
    g_clear_pointer(&applied, g_free);
    g_auto(GStrv) wanted = g_settings_get_strv(settings, "xkb-options");
    if (wanted[0]) apply(settings, NULL, NULL);
    else applied = g_strdup("");
    return G_SOURCE_REMOVE;
}

void fg_x11_xkb_options_keyboard_added(void) {
    if (!settings) return;
    /* One keyboard brings several devices, each added, attached and enabled in turn: wait for the last. */
    if (reapply_soon) g_source_remove(reapply_soon);
    reapply_soon = g_timeout_add(500, reapply, NULL);
}

void fg_x11_xkb_options_watch(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.input-sources", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "xkb-options")) return;
    server_options = query_server_options();
    settings = g_settings_new_full(schema, NULL, NULL); /* lives with the window manager */
    g_signal_connect(settings, "changed", G_CALLBACK(apply), NULL);
    apply(settings, NULL, NULL);
}
