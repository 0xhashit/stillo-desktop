#include "stillo.h"
#include <assert.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

int main(void) {
    FgAccel a;
    assert(fg_accel_parse("<Super>Return", &a) && a.sym == XKB_KEY_Return && a.mods == FG_MOD_SUPER);
    assert(fg_accel_parse("<Control><Alt><Shift>Right", &a) && a.sym == XKB_KEY_Right &&
           a.mods == (FG_MOD_CTRL | FG_MOD_ALT | FG_MOD_SHIFT));
    assert(fg_accel_parse("<Primary>L", &a) && a.sym == XKB_KEY_l && a.mods == FG_MOD_CTRL);
    assert(fg_accel_parse("<Super><Shift>1", &a) && a.sym == XKB_KEY_1);
    assert(!fg_accel_parse("<Super>", &a));
    assert(!fg_accel_parse("<Hyper>x", &a));
    assert(!fg_accel_parse("<Super>NotAKey", &a));
    assert(!fg_accel_parse("Super_L", &a));
    FgBindings b;
    fg_bindings_clear(&b);
    FgAccel term, lock, other;
    fg_accel_parse("<Super>Return", &term);
    fg_accel_parse("<Super>l", &lock);
    fg_accel_parse("<Super>t", &other);
    assert(fg_bindings_add(&b, FG_ACT_TERMINAL, term));
    assert(fg_bindings_add(&b, FG_ACT_LOCK, lock));
    /* A second action cannot claim an accelerator already in use. */
    assert(!fg_bindings_add(&b, FG_ACT_MINIMIZE, lock));
    assert(fg_bindings_conflict(&b, lock, -1) == FG_ACT_LOCK);
    assert(fg_bindings_conflict(&b, lock, FG_ACT_LOCK) == -1);
    assert(fg_bindings_conflict(&b, other, -1) == -1);
    FgAccel quit = {XKB_KEY_BackSpace, FG_MOD_CTRL | FG_MOD_ALT};
    assert(fg_bindings_conflict(&b, quit, -1) == FG_ACT_RESERVED);
    /* Runtime lookup ignores lock modifiers and letter case. */
    assert(fg_bindings_lookup(&b, XKB_KEY_L, FG_MOD_SUPER | 2 | 16) == FG_ACT_LOCK);
    assert(fg_bindings_lookup(&b, XKB_KEY_Return, FG_MOD_SUPER | FG_MOD_SHIFT) == -1);
    assert(strcmp(fg_action_key(FG_ACT_WORKSPACE_1 + 2), "workspace-3") == 0);
    assert(strcmp(fg_action_key(FG_ACT_MOVE_1 + 8), "move-to-workspace-9") == 0);
    assert(strcmp(fg_action_key(FG_ACT_MOVE_NEXT), "move-to-workspace-next") == 0);
    assert(strcmp(fg_action_key(FG_ACT_TILE_RIGHT_TWO_THIRDS), "tile-right-two-thirds") == 0);
    assert(strcmp(fg_action_key(FG_ACT_SHOW_DESKTOP_DISPLAY), "show-desktop-display") == 0);
    /* Super+Alt+Left (thirds) stays distinct from Ctrl+Alt+Left (workspaces) and Super+Left (halves). */
    FgAccel third, half;
    fg_accel_parse("<Super><Alt>Left", &third);
    fg_accel_parse("<Super>Left", &half);
    assert(fg_bindings_add(&b, FG_ACT_TILE_LEFT_THIRD, third) && fg_bindings_add(&b, FG_ACT_SNAP_LEFT, half));
    assert(fg_bindings_lookup(&b, XKB_KEY_Left, FG_MOD_SUPER | FG_MOD_ALT) == FG_ACT_TILE_LEFT_THIRD);
    assert(fg_bindings_lookup(&b, XKB_KEY_Left, FG_MOD_SUPER) == FG_ACT_SNAP_LEFT);
    for (int i = 0; i < FG_ACT_COUNT; ++i) assert(fg_action_key(i) && fg_action_title(i));
    return 0;
}
