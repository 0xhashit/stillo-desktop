/* The window switcher's list: grouping, filters, order, selection and layout (src/core/switcher.c). */
#include "../src/core/switcher.h"
#include <glib.h>

static int handles[8];

static FgSwitchWindow win(int i, const char *app, const char *profile, const char *title, unsigned ws, bool minimized,
                          uint64_t opened) {
    return (FgSwitchWindow){.handle = &handles[i], .app_id = app, .profile = profile, .title = title, .workspace = ws,
                            .monitor = i == 5 ? 1 : 0, .minimized = minimized, .focused = i == 0, .opened = opened,
                            .rect = {0, 0, 1200, 800}};
}

/* Most recently used first: Firefox (focused), Terminal, Firefox work profile, Firefox, Files (minimized),
 * Terminal on the second display, and Mail on workspace 2. */
static size_t sample(FgSwitchWindow *w) {
    w[0] = win(0, "firefox", NULL, "News", 0, false, 3);
    w[1] = win(1, "org.gnome.Terminal", NULL, "~", 0, false, 1);
    w[2] = win(2, "firefox", "firefox.desktop:Work", "Mail - Work", 0, false, 5);
    w[3] = win(3, "firefox", NULL, "Docs", 0, false, 2);
    w[4] = win(4, "org.gnome.Nautilus", NULL, "Home", 0, true, 4);
    w[5] = win(5, "org.gnome.Terminal", NULL, "build", 0, false, 6);
    w[6] = win(6, "thunderbird", NULL, "Inbox", 1, false, 0);
    return 7;
}

static void test_windows(void) {
    FgSwitchWindow w[8];
    size_t n = sample(w);
    FgSwitchPrefs p;
    fg_switch_prefs_defaults(&p);
    FgSwitchList l;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, 0, false));
    /* Workspace 2's window is left out; the minimized one comes last. */
    g_assert_cmpuint(l.entry_count, ==, 6);
    g_assert_true(fg_switch_face(&l, 5)->handle == &handles[4]);
    fg_switch_select_initial(&l, false);
    g_assert_true(fg_switch_chosen(&l) == &handles[1]); /* the previous window */
    fg_switch_select_initial(&l, true);
    g_assert_true(fg_switch_chosen(&l) == &handles[4]); /* backwards wraps to the last */
    g_assert_true(fg_switch_forget(&l, &handles[4]));
    g_assert_cmpuint(l.entry_count, ==, 5);
    fg_switch_free(&l);
    p.all_workspaces = true;
    p.current_monitor = true;
    p.minimized = false;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, 0, false));
    g_assert_cmpuint(l.entry_count, ==, 5); /* not the other display's or the minimized one, but workspace 2's */
    fg_switch_free(&l);
}

static void test_apps(void) {
    FgSwitchWindow w[8];
    size_t n = sample(w);
    FgSwitchPrefs p;
    fg_switch_prefs_defaults(&p);
    p.group = FG_SWITCH_GROUP_APPS;
    FgSwitchList l;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, -1, false));
    /* Firefox, Terminal, Firefox (Work), Files. */
    g_assert_cmpuint(l.entry_count, ==, 4);
    g_assert_cmpuint(l.entries[0].count, ==, 2);
    g_assert_cmpuint(l.entries[1].count, ==, 2);
    g_assert_cmpstr(fg_switch_profile_name(fg_switch_face(&l, 2)->profile), ==, "Work");
    fg_switch_select_initial(&l, false);
    g_assert_cmpuint(l.selected, ==, 1);
    l.selected = 0;
    g_assert_true(fg_switch_expand(&l)); /* Firefox's own windows */
    g_assert_cmpuint(l.entry_count, ==, 2);
    g_assert_true(fg_switch_chosen(&l) == &handles[3]);
    fg_switch_free(&l);
    p.profiles_apart = false;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, -1, false));
    g_assert_cmpuint(l.entry_count, ==, 3);
    g_assert_cmpuint(l.entries[0].count, ==, 3);
    fg_switch_free(&l);
}

static void test_single_app_and_order(void) {
    FgSwitchWindow w[8];
    size_t n = sample(w);
    FgSwitchPrefs p;
    fg_switch_prefs_defaults(&p);
    FgSwitchList l;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, -1, true));
    g_assert_cmpuint(l.entry_count, ==, 2); /* Firefox's windows, not the Work profile's */
    fg_switch_select_initial(&l, false);
    g_assert_true(fg_switch_chosen(&l) == &handles[3]);
    fg_switch_free(&l);
    p.order = FG_SWITCH_ORDER_OPENED;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, -1, false));
    g_assert_true(fg_switch_face(&l, 0)->handle == &handles[1]);
    g_assert_true(fg_switch_face(&l, 1)->handle == &handles[3]);
    fg_switch_select_initial(&l, false);
    g_assert_true(fg_switch_chosen(&l) == &handles[4]); /* the one opened after the focused window */
    fg_switch_free(&l);
}

static void test_layout(void) {
    FgSwitchWindow w[8];
    size_t n = sample(w);
    FgSwitchPrefs p;
    fg_switch_prefs_defaults(&p);
    p.all_workspaces = true;
    FgSwitchList l;
    g_assert_true(fg_switch_build(&l, &p, w, n, 0, -1, false));
    FgSwitchLayout layout;
    fg_switch_layout(&layout, &l, 1800, 1000);
    g_assert_cmpuint(layout.count, ==, 7);
    g_assert_cmpint(layout.width, <=, 1800);
    g_assert_cmpint(layout.height, <=, 1000);
    for (size_t i = 0; i < layout.count; ++i) {
        FgRect c = layout.cells[i].card;
        g_assert_cmpint(fg_switch_hit(&layout, c.x + c.width / 2, c.y + c.height / 2), ==, (long)i);
    }
    fg_switch_layout_free(&layout);
    /* A narrow display wraps the previews into rows and shrinks them to fit. */
    fg_switch_layout(&layout, &l, 600, 500);
    g_assert_cmpint(layout.width, <=, 600);
    g_assert_cmpint(layout.height, <=, 500);
    g_assert_cmpint(layout.cells[6].card.y, >, layout.cells[0].card.y);
    fg_switch_layout_free(&layout);
    fg_switch_free(&l);
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/switcher/windows", test_windows);
    g_test_add_func("/switcher/apps", test_apps);
    g_test_add_func("/switcher/single-app-and-order", test_single_app_and_order);
    g_test_add_func("/switcher/layout", test_layout);
    return g_test_run();
}
