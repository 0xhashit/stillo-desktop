/* Notification banners the pointer rests on (Settings > Notifications > "When the pointer rests on a banner").
 * Both window managers watch dunst's banners: with notification-hover "dismiss", a banner the pointer has
 * stayed on for FG_BANNER_DWELL_MS is closed as if right-clicked, unless it was clicked meanwhile. "keep" is
 * dunst's own pause_on_mouse_over, written by the shell. */
#ifndef STILLO_BANNER_HOVER_H
#define STILLO_BANNER_HOVER_H

#include <gio/gio.h>
#include <stdbool.h>

#define FG_BANNER_DWELL_MS 1000

/* Read when the pointer reaches a banner, so a change in Settings applies at once. */
static inline bool fg_banner_hover_dismisses(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    bool dismiss = false;
    if (schema && g_settings_schema_has_key(schema, "notification-hover")) {
        GSettings *prefs = g_settings_new_full(schema, NULL, NULL);
        char *mode = g_settings_get_string(prefs, "notification-hover");
        dismiss = g_strcmp0(mode, "dismiss") == 0;
        g_free(mode);
        g_object_unref(prefs);
    }
    if (schema) g_settings_schema_unref(schema);
    return dismiss;
}

#endif
