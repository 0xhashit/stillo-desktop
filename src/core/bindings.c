#include "stillo.h"
#include <gio/gio.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

#define KEYBINDINGS_SCHEMA "org.stillo.desktop.keybindings"

static const struct {
    const char *key, *title;
} actions[FG_ACT_WORKSPACE_1] = {
    [FG_ACT_OVERVIEW] = {"toggle-overview", "Open overview (in addition to Super)"},
    [FG_ACT_TERMINAL] = {"terminal", "Open terminal"},
    [FG_ACT_LOCK] = {"lock-screen", "Lock session"},
    [FG_ACT_AGENT_TRANSLATE] = {"agent-translate", "Translate the selected text (Stillo Agent)"},
    [FG_ACT_SCREENSHOT_UI] = {"screenshot-ui", "Screenshot and recording bar"},
    [FG_ACT_SCREENSHOT_SCREEN] = {"screenshot-screen", "Capture the screen"},
    [FG_ACT_SCREENSHOT_WINDOW] = {"screenshot-window", "Capture the active window"},
    [FG_ACT_SCREENSHOT_AREA] = {"screenshot-area", "Capture a selected area"},
    [FG_ACT_SCREEN_RECORD] = {"screen-record", "Start or stop a screen recording"},
    [FG_ACT_SWITCH_WINDOWS] = {"switch-windows", "Switch windows"},
    [FG_ACT_SWITCH_GROUP] = {"switch-group", "Switch windows of the same app"},
    [FG_ACT_CLOSE] = {"close", "Close window"},
    [FG_ACT_MINIMIZE] = {"minimize", "Minimize window"},
    [FG_ACT_SNAP_LEFT] = {"snap-left", "Snap to the left half"},
    [FG_ACT_SNAP_RIGHT] = {"snap-right", "Snap to the right half"},
    [FG_ACT_MAXIMIZE] = {"maximize", "Maximize window"},
    [FG_ACT_RESTORE] = {"restore", "Restore window size"},
    [FG_ACT_PIP] = {"picture-in-picture", "Picture in picture"},
    [FG_ACT_SHOW_DESKTOP] = {"show-desktop", "Show the desktop, or bring the windows back"},
    [FG_ACT_SHOW_DESKTOP_DISPLAY] = {"show-desktop-display", "Show the desktop on the current display only"},
    [FG_ACT_TILE_TOP_LEFT] = {"tile-top-left", "Tile to the top-left quarter"},
    [FG_ACT_TILE_TOP_RIGHT] = {"tile-top-right", "Tile to the top-right quarter"},
    [FG_ACT_TILE_BOTTOM_LEFT] = {"tile-bottom-left", "Tile to the bottom-left quarter"},
    [FG_ACT_TILE_BOTTOM_RIGHT] = {"tile-bottom-right", "Tile to the bottom-right quarter"},
    [FG_ACT_TILE_LEFT_THIRD] = {"tile-left-third", "Tile to the left third"},
    [FG_ACT_TILE_CENTER_THIRD] = {"tile-center-third", "Tile to the center third"},
    [FG_ACT_TILE_RIGHT_THIRD] = {"tile-right-third", "Tile to the right third"},
    [FG_ACT_TILE_LEFT_TWO_THIRDS] = {"tile-left-two-thirds", "Tile to the left two thirds"},
    [FG_ACT_TILE_RIGHT_TWO_THIRDS] = {"tile-right-two-thirds", "Tile to the right two thirds"},
    [FG_ACT_WORKSPACE_PREV] = {"workspace-previous", "Previous workspace"},
    [FG_ACT_WORKSPACE_NEXT] = {"workspace-next", "Next workspace"},
    [FG_ACT_MOVE_PREV] = {"move-to-workspace-previous", "Move window to the previous workspace"},
    [FG_ACT_MOVE_NEXT] = {"move-to-workspace-next", "Move window to the next workspace"},
};

const char *fg_action_key(FgAction a) {
    static char numbered[FG_ACT_COUNT][32];
    if (a < 0 || a >= FG_ACT_COUNT) return NULL;
    if (a < FG_ACT_WORKSPACE_1) return actions[a].key;
    if (!numbered[a][0])
        g_snprintf(numbered[a], sizeof(numbered[a]), a < FG_ACT_MOVE_1 ? "workspace-%d" : "move-to-workspace-%d",
                   (int)(a < FG_ACT_MOVE_1 ? a - FG_ACT_WORKSPACE_1 : a - FG_ACT_MOVE_1) + 1);
    return numbered[a];
}

const char *fg_action_title(FgAction a) {
    static char numbered[FG_ACT_COUNT][48];
    if (a < 0 || a >= FG_ACT_COUNT) return NULL;
    if (a < FG_ACT_WORKSPACE_1) return actions[a].title;
    if (!numbered[a][0])
        g_snprintf(numbered[a], sizeof(numbered[a]), a < FG_ACT_MOVE_1 ? "Switch to workspace %d" :
                   "Move window to workspace %d",
                   (int)(a < FG_ACT_MOVE_1 ? a - FG_ACT_WORKSPACE_1 : a - FG_ACT_MOVE_1) + 1);
    return numbered[a];
}

uint32_t fg_keysym_normalize(uint32_t sym) {
    if (sym == XKB_KEY_ISO_Left_Tab) return XKB_KEY_Tab;
    if (sym == XKB_KEY_Super_R) return XKB_KEY_Super_L;
    return xkb_keysym_to_lower(sym);
}

bool fg_accel_parse(const char *text, FgAccel *out) {
    if (!text || !out) return false;
    uint32_t mods = 0;
    const char *p = text;
    while (*p == '<') {
        const char *end = strchr(p, '>');
        if (!end) return false;
        size_t n = (size_t)(end - p - 1);
        const char *name = p + 1;
        if ((n == 5 && g_ascii_strncasecmp(name, "Shift", n) == 0)) mods |= FG_MOD_SHIFT;
        else if ((n == 7 && g_ascii_strncasecmp(name, "Control", n) == 0) ||
                 (n == 4 && g_ascii_strncasecmp(name, "Ctrl", n) == 0) ||
                 (n == 7 && g_ascii_strncasecmp(name, "Primary", n) == 0)) mods |= FG_MOD_CTRL;
        else if ((n == 3 && g_ascii_strncasecmp(name, "Alt", n) == 0) ||
                 (n == 4 && g_ascii_strncasecmp(name, "Mod1", n) == 0)) mods |= FG_MOD_ALT;
        else if ((n == 5 && g_ascii_strncasecmp(name, "Super", n) == 0) ||
                 (n == 4 && g_ascii_strncasecmp(name, "Mod4", n) == 0) ||
                 (n == 4 && g_ascii_strncasecmp(name, "Meta", n) == 0)) mods |= FG_MOD_SUPER;
        else return false;
        p = end + 1;
    }
    if (!*p) return false;
    xkb_keysym_t sym = xkb_keysym_from_name(p, XKB_KEYSYM_NO_FLAGS);
    if (sym == XKB_KEY_NoSymbol) sym = xkb_keysym_from_name(p, XKB_KEYSYM_CASE_INSENSITIVE);
    if (sym == XKB_KEY_NoSymbol) return false;
    sym = fg_keysym_normalize(sym);
    /* A modifier key on its own is only meaningful as the Super tap, which stays built in. */
    if ((sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R) || sym == XKB_KEY_ISO_Level3_Shift) return false;
    out->sym = sym;
    out->mods = mods;
    return true;
}

bool fg_accel_reserved(FgAccel a) {
    /* Terminating the session and the overview's Super tap cannot be taken over. */
    return (a.sym == XKB_KEY_BackSpace && a.mods == (FG_MOD_CTRL | FG_MOD_ALT)) ||
           (a.sym == XKB_KEY_Super_L && a.mods == 0);
}

void fg_bindings_clear(FgBindings *b) {
    memset(b, 0, sizeof(*b));
}

int fg_bindings_lookup(const FgBindings *b, uint32_t sym, uint32_t mods) {
    sym = fg_keysym_normalize(sym);
    mods &= FG_MOD_MASK;
    for (int a = 0; a < FG_ACT_COUNT; ++a)
        for (unsigned i = 0; i < b->count[a]; ++i)
            if (b->accel[a][i].sym == sym && b->accel[a][i].mods == mods) return a;
    for (unsigned i = 0; i < b->plugin_count; ++i)
        if (b->plugin_accel[i].sym == sym && b->plugin_accel[i].mods == mods) return FG_ACT_COUNT + (int)i;
    return -1;
}

int fg_bindings_conflict(const FgBindings *b, FgAccel accel, int ignore) {
    if (fg_accel_reserved(accel)) return FG_ACT_RESERVED;
    for (int a = 0; a < FG_ACT_COUNT; ++a) {
        if (a == ignore) continue;
        for (unsigned i = 0; i < b->count[a]; ++i)
            if (b->accel[a][i].sym == accel.sym && b->accel[a][i].mods == accel.mods) return a;
    }
    return -1;
}

bool fg_bindings_add(FgBindings *b, FgAction a, FgAccel accel) {
    if (a < 0 || a >= FG_ACT_COUNT || b->count[a] >= FG_BINDINGS_PER_ACTION) return false;
    if (fg_bindings_conflict(b, accel, -1) != -1) return false;
    b->accel[a][b->count[a]++] = accel;
    return true;
}

void fg_bindings_load(FgBindings *b) {
    fg_bindings_clear(b);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, KEYBINDINGS_SCHEMA, TRUE) : NULL;
    if (!schema) return;
    static GSettings *settings;
    if (!settings) settings = g_settings_new_full(schema, NULL, NULL);
    for (int a = 0; a < FG_ACT_COUNT; ++a) {
        if (!g_settings_schema_has_key(schema, fg_action_key(a))) continue;
        g_auto(GStrv) values = g_settings_get_strv(settings, fg_action_key(a));
        for (int i = 0; values[i]; ++i) {
            FgAccel accel;
            if (!fg_accel_parse(values[i], &accel)) {
                g_warning("Ignoring unreadable shortcut %s for %s", values[i], fg_action_key(a));
                continue;
            }
            /* The first action that claims an accelerator keeps it. Settings refuses such conflicts. */
            if (!fg_bindings_add(b, a, accel))
                g_warning("Ignoring conflicting shortcut %s for %s", values[i], fg_action_key(a));
        }
    }
    /* Plugin shortcuts never take an accelerator from a built-in action or from each other. */
    if (!g_settings_schema_has_key(schema, "plugin-shortcuts")) return;
    g_autoptr(GVariant) plugins = g_settings_get_value(settings, "plugin-shortcuts");
    GVariantIter iter;
    const char *key, *value;
    g_variant_iter_init(&iter, plugins);
    while (g_variant_iter_next(&iter, "{&s&s}", &key, &value) && b->plugin_count < FG_PLUGIN_SHORTCUTS_MAX) {
        FgAccel accel;
        if (!*value || strlen(key) >= sizeof(b->plugin_key[0]) || !fg_accel_parse(value, &accel)) continue;
        if (fg_bindings_lookup(b, accel.sym, accel.mods) != -1 || fg_accel_reserved(accel)) {
            g_warning("Ignoring plugin shortcut %s for %s: the keys are already in use", value, key);
            continue;
        }
        b->plugin_accel[b->plugin_count] = accel;
        g_strlcpy(b->plugin_key[b->plugin_count], key, sizeof(b->plugin_key[0]));
        b->plugin_count++;
    }
}
