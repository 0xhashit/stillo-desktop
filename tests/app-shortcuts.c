/* GlobalShortcuts triggers as apps send them (src/portal/app-shortcuts.c). */
#include "app-shortcuts.h"
#include <xkbcommon/xkbcommon.h>

static void parses(const char *trigger, guint32 sym, guint32 mods, const char *label) {
    guint32 s = 0, m = 0;
    g_assert_true(fg_shortcut_parse(trigger, &s, &m));
    g_assert_cmphex(s, ==, sym);
    g_assert_cmphex(m, ==, mods);
    g_autofree char *l = fg_shortcut_label(trigger);
    g_assert_cmpstr(l, ==, label);
}

static void test_triggers(void) {
    parses("CTRL+w", XKB_KEY_w, FG_SHORTCUT_CTRL, "Ctrl+W"); /* what Discord sends */
    parses("CTRL+W", XKB_KEY_w, FG_SHORTCUT_CTRL, "Ctrl+W");
    parses("<Control>w", XKB_KEY_w, FG_SHORTCUT_CTRL, "Ctrl+W");
    parses("<Control><Shift>F5", XKB_KEY_F5, FG_SHORTCUT_CTRL | FG_SHORTCUT_SHIFT, "Ctrl+Shift+F5");
    parses("LOGO+ALT+space", XKB_KEY_space, FG_SHORTCUT_SUPER | FG_SHORTCUT_ALT, "Alt+Super+Space");
    parses("CTRL++", XKB_KEY_plus, FG_SHORTCUT_CTRL, "Ctrl++");
    parses("F13", XKB_KEY_F13, 0, "F13");
    parses("NUM+CTRL+a", XKB_KEY_a, FG_SHORTCUT_CTRL, "Ctrl+A");
    g_assert_false(fg_shortcut_parse("", NULL, NULL));
    g_assert_false(fg_shortcut_parse(NULL, NULL, NULL));
    g_assert_false(fg_shortcut_parse("CTRL+", NULL, NULL));
    g_assert_false(fg_shortcut_parse("CTRL+Control_L", NULL, NULL));
    g_assert_false(fg_shortcut_parse("HYPERDRIVE+w", NULL, NULL));
    g_assert_false(fg_shortcut_parse("CTRL+notakey", NULL, NULL));
    g_assert_null(fg_shortcut_label("CTRL+notakey"));
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/app-shortcuts/triggers", test_triggers);
    return g_test_run();
}
