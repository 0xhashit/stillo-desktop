/* Per-app notification preferences: see notification-apps.h. */
#include "notification-apps.h"

#include <string.h>

#define KEY "notification-apps"

GSettings *fg_note_apps_settings(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    gboolean usable = schema && g_settings_schema_has_key(schema, KEY);
    GSettings *settings = usable ? g_settings_new_full(schema, NULL, NULL) : NULL;
    if (schema) g_settings_schema_unref(schema);
    return settings;
}

static GDesktopAppInfo *app_with_id(const char *name) {
    char *id = g_str_has_suffix(name, ".desktop") ? g_strdup(name) : g_strconcat(name, ".desktop", NULL);
    GDesktopAppInfo *info = g_desktop_app_info_new(id);
    g_free(id);
    return info;
}

GDesktopAppInfo *fg_note_app_info(const char *appname, const char *entry) {
    if (entry && *entry) {
        GDesktopAppInfo *info = app_with_id(entry);
        if (info) return info;
    }
    if (!appname || !*appname || strchr(appname, '/')) return NULL;
    GDesktopAppInfo *info = app_with_id(appname);
    if (!info) {
        char *lower = g_ascii_strdown(appname, -1);
        info = app_with_id(lower);
        g_free(lower);
    }
    if (info) return info;
    /* Only an app whose name is exactly the sender's: a loose search would name the wrong app. */
    char ***found = g_desktop_app_info_search(appname);
    for (int i = 0; found[i] && !info; i++)
        for (int j = 0; found[i][j] && !info; j++) {
            GDesktopAppInfo *candidate = g_desktop_app_info_new(found[i][j]);
            if (!candidate) continue;
            const char *name = g_app_info_get_name(G_APP_INFO(candidate));
            const char *shown = g_app_info_get_display_name(G_APP_INFO(candidate));
            if ((name && g_utf8_collate(name, appname) == 0) || (shown && g_utf8_collate(shown, appname) == 0))
                info = candidate;
            else
                g_object_unref(candidate);
        }
    for (int i = 0; found[i]; i++) g_strfreev(found[i]);
    g_free(found);
    return info;
}

char *fg_note_app_key(const char *appname, const char *entry) {
    GDesktopAppInfo *info = fg_note_app_info(appname, entry);
    const char *id = info ? g_app_info_get_id(G_APP_INFO(info)) : NULL;
    char *key = id ? g_strdup(id) : g_strconcat("name:", appname && *appname ? appname : "Other", NULL);
    if (info) g_object_unref(info);
    return key;
}

static gboolean flag(GVariant *values, const char *field) {
    gboolean value = TRUE;
    g_variant_lookup(values, field, "b", &value);
    return value;
}

static char *text(GVariant *values, const char *field) {
    const char *value = "";
    g_variant_lookup(values, field, "&s", &value);
    return g_strdup(value);
}

static FgNoteApp *app_from(const char *key, GVariant *values) {
    FgNoteApp *app = g_new0(FgNoteApp, 1);
    app->key = g_strdup(key);
    app->name = text(values, "name");
    app->appname = text(values, "appname");
    app->entry = text(values, "entry");
    if (!*app->name) {
        g_free(app->name);
        app->name = g_strdup(*app->appname ? app->appname : g_str_has_prefix(key, "name:") ? key + 5 : key);
    }
    app->allow = flag(values, "allow");
    app->banners = flag(values, "banners");
    app->sound = flag(values, "sound");
    app->previews = flag(values, "previews");
    return app;
}

void fg_note_app_free(FgNoteApp *app) {
    if (!app) return;
    g_free(app->key);
    g_free(app->name);
    g_free(app->appname);
    g_free(app->entry);
    g_free(app);
}

static int by_name(gconstpointer a, gconstpointer b) {
    const FgNoteApp *x = *(FgNoteApp *const *)a, *y = *(FgNoteApp *const *)b;
    char *p = g_utf8_casefold(x->name, -1), *q = g_utf8_casefold(y->name, -1);
    int order = g_utf8_collate(p, q);
    g_free(p);
    g_free(q);
    return order;
}

GPtrArray *fg_note_apps_list(GSettings *settings) {
    GPtrArray *apps = g_ptr_array_new_with_free_func((GDestroyNotify)fg_note_app_free);
    if (!settings) return apps;
    GVariant *all = g_settings_get_value(settings, KEY);
    GVariantIter iter;
    const char *key;
    GVariant *values;
    g_variant_iter_init(&iter, all);
    while (g_variant_iter_next(&iter, "{&s@a{sv}}", &key, &values)) {
        g_ptr_array_add(apps, app_from(key, values));
        g_variant_unref(values);
    }
    g_variant_unref(all);
    g_ptr_array_sort(apps, by_name);
    return apps;
}

FgNoteApp *fg_note_app_get(GSettings *settings, const char *key) {
    if (!settings || !key) return NULL;
    GVariant *all = g_settings_get_value(settings, KEY);
    GVariant *values = g_variant_lookup_value(all, key, G_VARIANT_TYPE("a{sv}"));
    FgNoteApp *app = values ? app_from(key, values) : NULL;
    if (values) g_variant_unref(values);
    g_variant_unref(all);
    return app;
}

/* Writes the dictionary again with one app's values changed by edit (or the app left out when edit
 * returns NULL). */
static void rewrite(GSettings *settings, const char *key, GVariant *(*edit)(GVariant *old, gpointer data),
                    gpointer data) {
    GVariant *all = g_settings_get_value(settings, KEY);
    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a{sa{sv}}"));
    GVariantIter iter;
    const char *name;
    GVariant *values;
    gboolean found = FALSE;
    g_variant_iter_init(&iter, all);
    while (g_variant_iter_next(&iter, "{&s@a{sv}}", &name, &values)) {
        if (g_str_equal(name, key)) {
            found = TRUE;
            GVariant *changed = edit(values, data);
            if (changed) g_variant_builder_add(&out, "{s@a{sv}}", name, changed);
        } else {
            g_variant_builder_add(&out, "{s@a{sv}}", name, values);
        }
        g_variant_unref(values);
    }
    if (!found) {
        GVariant *empty = g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0);
        g_variant_ref_sink(empty);
        GVariant *changed = edit(empty, data);
        if (changed) g_variant_builder_add(&out, "{s@a{sv}}", key, changed);
        g_variant_unref(empty);
    }
    g_settings_set_value(settings, KEY, g_variant_builder_end(&out));
    g_variant_unref(all);
}

typedef struct {
    const char *field;
    GVariant *value; /* floating */
} Change;

static GVariant *with_field(GVariant *old, gpointer data) {
    Change *change = data;
    GVariantDict dict;
    g_variant_dict_init(&dict, old);
    g_variant_dict_insert_value(&dict, change->field, change->value);
    return g_variant_dict_end(&dict);
}

void fg_note_app_set(GSettings *settings, const char *key, const char *field, gboolean value) {
    if (!settings || !key) return;
    Change change = {field, g_variant_new_boolean(value)};
    rewrite(settings, key, with_field, &change);
}

typedef struct {
    const char *name, *appname, *entry;
} Seen;

static GVariant *with_names(GVariant *old, gpointer data) {
    Seen *seen = data;
    GVariantDict dict;
    g_variant_dict_init(&dict, old);
    g_variant_dict_insert(&dict, "name", "s", seen->name);
    g_variant_dict_insert(&dict, "appname", "s", seen->appname);
    g_variant_dict_insert(&dict, "entry", "s", seen->entry);
    return g_variant_dict_end(&dict);
}

char *fg_note_app_record(GSettings *settings, const char *appname, const char *entry) {
    GDesktopAppInfo *info = fg_note_app_info(appname, entry);
    const char *id = info ? g_app_info_get_id(G_APP_INFO(info)) : NULL;
    const char *sender = appname && *appname ? appname : "Other";
    char *key = id ? g_strdup(id) : g_strconcat("name:", sender, NULL);
    if (settings) {
        FgNoteApp *known = fg_note_app_get(settings, key);
        Seen seen = {info ? g_app_info_get_display_name(G_APP_INFO(info)) : sender, sender, id ? id : ""};
        /* Written only when something changed, so a busy app does not keep rewriting dconf. */
        if (!known || g_strcmp0(known->appname, seen.appname) != 0 || g_strcmp0(known->entry, seen.entry) != 0 ||
            g_strcmp0(known->name, seen.name) != 0)
            rewrite(settings, key, with_names, &seen);
        fg_note_app_free(known);
    }
    if (info) g_object_unref(info);
    return key;
}

static GVariant *drop(GVariant *old, gpointer data) {
    (void)old; (void)data;
    return NULL;
}

void fg_note_app_forget(GSettings *settings, const char *key) {
    if (settings && key) rewrite(settings, key, drop, NULL);
}

GIcon *fg_note_app_icon(const FgNoteApp *app) {
    GDesktopAppInfo *info = fg_note_app_info(app->appname, app->entry);
    GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
    if (icon) g_object_ref(icon);
    if (info) g_object_unref(info);
    return icon;
}
