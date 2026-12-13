// Settings > Accessibility: seeing, motion, the screen reader and locking.
#include "settings.h"

static GSettings *schema_settings(const char *id, const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, key))
        return NULL;
    return g_settings_new_full(schema, NULL, NULL);
}

static GtkWidget *bound_switch(GSettings *settings, const char *key, GSettingsBindFlags flags) {
    GtkWidget *control = gtk_switch_new();
    g_settings_bind(settings, key, control, "active", flags);
    g_object_set_data_full(G_OBJECT(control), "settings", g_object_ref(settings), g_object_unref);
    return control;
}

// Large text is the usual 1.25 text factor; any other factor stays adjustable under Appearance.
static gboolean large_get(GValue *value, GVariant *variant, gpointer data) {
    (void)data;
    g_value_set_boolean(value, g_variant_get_double(variant) >= 1.2);
    return TRUE;
}

static GVariant *large_set(const GValue *value, const GVariantType *type, gpointer data) {
    (void)type;
    (void)data;
    return g_variant_new_double(g_value_get_boolean(value) ? 1.25 : 1.0);
}

static void row_switch(GtkWidget *group, const char *title, const char *detail, GtkWidget *control) {
    AtkObject *accessible = gtk_widget_get_accessible(control);
    atk_object_set_name(accessible, title);
    if (detail)
        atk_object_set_description(accessible, detail);
    fg_row(group, title, detail, control);
}

void fg_accessibility_page(GtkWidget *body, GSettings *desktop) {
    g_autoptr(GSettings) interface = schema_settings("org.gnome.desktop.interface", "text-scaling-factor");
    g_autoptr(GSettings) a11y = schema_settings("org.gnome.desktop.a11y.interface", "high-contrast");
    g_autoptr(GSettings) apps = schema_settings("org.gnome.desktop.a11y.applications", "screen-reader-enabled");

    GtkWidget *seeing = fg_group(body, "Seeing");
    if (a11y)
        row_switch(seeing, "High contrast", "Solid black and white shell with strong focus outlines.",
                   bound_switch(a11y, "high-contrast", G_SETTINGS_BIND_DEFAULT));
    if (interface) {
        GtkWidget *large = gtk_switch_new();
        g_settings_bind_with_mapping(interface, "text-scaling-factor", large, "active", G_SETTINGS_BIND_DEFAULT,
                                     large_get, large_set, NULL, NULL);
        row_switch(seeing, "Large text", "Scale text in the shell and applications by 125%.", large);
    }
    if (desktop)
        row_switch(seeing, "Opaque shell surfaces", "Draw the top bar, dock and launcher without transparency.",
                   bound_switch(desktop, "opaque-surfaces", G_SETTINGS_BIND_DEFAULT));
    if (interface)
        row_switch(seeing, "Reduce motion", "Skip overview, window and minimize animations.",
                   bound_switch(interface, "enable-animations", G_SETTINGS_BIND_INVERT_BOOLEAN));

    if (apps) {
        GtkWidget *hearing = fg_group(body, "Screen reader");
        g_autofree char *orca = g_find_program_in_path("orca");
        row_switch(hearing, "Screen reader",
                   orca ? "Read the shell and applications aloud with Orca."
                        : "Install the orca package to have the desktop read aloud.",
                   bound_switch(apps, "screen-reader-enabled", G_SETTINGS_BIND_DEFAULT));
    }

    if (desktop) {
        GtkWidget *locking = fg_group(body, "Locking");
        row_switch(locking, "Lock before suspend", "Lock the screen when the computer goes to sleep.",
                   bound_switch(desktop, "lock-on-suspend", G_SETTINGS_BIND_DEFAULT));
    }
    GtkWidget *keys = fg_group(body, "Keyboard");
    fg_row(keys, "Overview and search", "Super opens the overview with the search field focused. F6 moves between "
           "the search and the open windows, arrow keys or Tab pick one, Return opens it and Escape closes the "
           "overview.", NULL);
    fg_row(keys, "Settings", "Ctrl+F searches Settings. Tab and the arrow keys move through pages and controls.", NULL);
}
