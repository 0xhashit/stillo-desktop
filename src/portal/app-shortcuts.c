#include "app-shortcuts.h"
#include <string.h>
#include <xkbcommon/xkbcommon.h>

char *fg_app_shortcuts_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "app-shortcuts.ini", NULL);
}

GKeyFile *fg_app_shortcuts_load(void) {
    GKeyFile *file = g_key_file_new();
    g_autofree char *path = fg_app_shortcuts_path();
    g_key_file_load_from_file(file, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    return file;
}

gboolean fg_app_shortcuts_save(GKeyFile *file) {
    g_autofree char *path = fg_app_shortcuts_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(file, path, &error)) {
        g_warning("Could not save %s: %s", path, error->message);
        return FALSE;
    }
    return TRUE;
}

static guint32 modifier(const char *name, gsize len) {
    static const struct { const char *name; guint32 bit; } names[] = {
        {"ctrl", FG_SHORTCUT_CTRL},   {"control", FG_SHORTCUT_CTRL}, {"primary", FG_SHORTCUT_CTRL},
        {"alt", FG_SHORTCUT_ALT},     {"mod1", FG_SHORTCUT_ALT},     {"shift", FG_SHORTCUT_SHIFT},
        {"logo", FG_SHORTCUT_SUPER},  {"super", FG_SHORTCUT_SUPER},  {"meta", FG_SHORTCUT_SUPER},
        {"mod4", FG_SHORTCUT_SUPER},  {"num", 0},                    {"numlock", 0},
    };
    for (gsize i = 0; i < G_N_ELEMENTS(names); ++i)
        if (strlen(names[i].name) == len && g_ascii_strncasecmp(name, names[i].name, len) == 0) return names[i].bit | 0x80000000u;
    return 0;
}

gboolean fg_shortcut_parse(const char *trigger, guint32 *keysym, guint32 *mods) {
    if (!trigger) return FALSE;
    while (g_ascii_isspace(*trigger)) ++trigger;
    guint32 found = 0;
    const char *p = trigger;
    /* GTK style: <Control><Shift>w */
    while (*p == '<') {
        const char *end = strchr(p, '>');
        if (!end) return FALSE;
        guint32 m = modifier(p + 1, (gsize)(end - p - 1));
        if (!m) return FALSE;
        found |= m;
        p = end + 1;
    }
    /* XDG style: CTRL+SHIFT+w; a lone "+" or one at the end is the plus key itself. */
    for (const char *plus; (plus = strchr(p, '+')) && plus != p && plus[1];) {
        guint32 m = modifier(p, (gsize)(plus - p));
        if (!m) return FALSE;
        found |= m;
        p = plus + 1;
    }
    if (!*p) return FALSE;
    g_autofree char *name = g_strstrip(g_strdup(p));
    xkb_keysym_t sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
    if (sym == XKB_KEY_NoSymbol) sym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
    if (sym == XKB_KEY_NoSymbol && g_utf8_strlen(name, -1) == 1) sym = xkb_utf32_to_keysym(g_utf8_get_char(name));
    if (sym == XKB_KEY_NoSymbol) return FALSE;
    /* A shortcut needs a key besides its modifiers. */
    if ((sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R) || sym == XKB_KEY_ISO_Level3_Shift) return FALSE;
    if (keysym) *keysym = xkb_keysym_to_lower(sym);
    if (mods) *mods = found & ~0x80000000u;
    return TRUE;
}

char *fg_shortcut_label(const char *trigger) {
    guint32 sym, mods;
    if (!fg_shortcut_parse(trigger, &sym, &mods)) return NULL;
    GString *label = g_string_new(NULL);
    if (mods & FG_SHORTCUT_CTRL) g_string_append(label, "Ctrl+");
    if (mods & FG_SHORTCUT_ALT) g_string_append(label, "Alt+");
    if (mods & FG_SHORTCUT_SHIFT) g_string_append(label, "Shift+");
    if (mods & FG_SHORTCUT_SUPER) g_string_append(label, "Super+");
    guint32 ch = xkb_keysym_to_utf32(xkb_keysym_to_upper(sym));
    if (ch > 0x20 && ch != 0x7f) g_string_append_unichar(label, ch);
    else {
        char name[64];
        xkb_keysym_get_name(sym, name, sizeof(name));
        g_string_append(label, strcmp(name, "space") == 0 ? "Space" : name);
    }
    return g_string_free(label, FALSE);
}
