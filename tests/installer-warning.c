/* Installer plan and diagnostic checks without accessing a target disk. */
#include "../src/installer/install.h"
#include <string.h>

static void check(const char *input, const char *expected) {
    g_autofree char *reason = install_pacman_reason(input);
    g_assert_cmpstr(reason, ==, expected);
}

int main(void) {
    InstallPlan plan = {0};
    g_autofree char *dark = install_plan_serialize(&plan);
    g_assert_nonnull(strstr(dark, "light=false\n"));
    plan.light = TRUE;
    g_autofree char *light = install_plan_serialize(&plan);
    g_assert_nonnull(strstr(light, "light=true\n"));

    g_autoptr(GString) log = g_string_new("Download the package lists failed: ");
    for (int i = 0; i < 1000; i++)
        g_string_append_printf(log, "error: failed retrieving file 'core.db' from mirror%d.example : "
                                    "Could not resolve host: mirror%d.example\n", i, i);
    g_string_append(log, "error: failed to synchronize all databases (failed to retrieve some files)\n");
    const char *offline = "Stillo could not reach the package mirrors. Check your internet connection";
    check(log->str, offline);
    check("error: Temporary failure in name resolution", offline);
    check("error: Network is unreachable", offline);

    /* A mirror that failed earlier must not hide a different final cause. */
    g_string_append(log, "error: invalid package signature\n");
    check(log->str, "invalid package signature");
    check("error: package missing\nerror: package missing", "package missing");
    check("error: database locked\nerror: permission denied", "database locked. permission denied");
    check("build failed\n==> target unavailable\n \n", "target unavailable");
    check(NULL, "pacman failed");

    g_string_assign(log, "error: first ");
    for (int i = 0; i < 400; i++) g_string_append(log, "€");
    g_string_append(log, "\nerror: final cause");
    g_autofree char *reason = install_pacman_reason(log->str);
    g_assert_cmpuint(strlen(reason), <=, 320);
    g_assert_true(g_utf8_validate(reason, -1, NULL));
    g_assert_true(g_str_has_prefix(reason, "first "));
    g_assert_true(g_str_has_suffix(reason, "final cause"));
    g_assert_nonnull(strstr(reason, "…"));
    return 0;
}
