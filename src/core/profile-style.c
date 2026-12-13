#include "profile-style.h"
#include <glib.h>
#include <string.h>

static GKeyFile *cache;

const char *fg_profile_styles_file(void) {
    return "app-profiles.ini";
}

char *fg_profile_styles_dir(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", NULL);
}

void fg_profile_styles_reload(void) {
    g_clear_pointer(&cache, g_key_file_unref);
}

static GKeyFile *load(void) {
    if (cache) return cache;
    cache = g_key_file_new();
    g_autofree char *dir = fg_profile_styles_dir();
    g_autofree char *path = g_build_filename(dir, fg_profile_styles_file(), NULL);
    g_key_file_load_from_file(cache, path, G_KEY_FILE_NONE, NULL);
    return cache;
}

static bool parse_hex(const char *text, uint32_t *rgb) {
    while (*text == ' ') text++;
    if (*text == '#') text++;
    if (strlen(text) < 6) return false;
    uint32_t value = 0;
    for (int i = 0; i < 6; i++) {
        int digit = g_ascii_xdigit_value(text[i]);
        if (digit < 0) return false;
        value = value << 4 | (uint32_t)digit;
    }
    *rgb = value;
    return true;
}

bool fg_profile_border(const char *tag, uint32_t *rgb) {
    const char *colon = tag ? strchr(tag, ':') : NULL;
    if (!colon || colon == tag || !colon[1]) return false;
    g_autofree char *app = g_strndup(tag, colon - tag);
    const char *profile = colon + 1;
    g_auto(GStrv) entries = g_key_file_get_string_list(load(), app, "BorderColors", NULL, NULL);
    for (char **e = entries; e && *e; e++) {
        /* "<profile>=<colour>"; a profile name may itself contain '=', so split at the last one. */
        char *equals = strrchr(*e, '=');
        if (!equals) continue;
        *equals = '\0';
        if (strcmp(g_strstrip(*e), profile) == 0) return parse_hex(equals + 1, rgb);
    }
    return false;
}
