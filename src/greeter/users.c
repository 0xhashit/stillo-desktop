/* Who can log in. AccountsService knows the same list GDM shows (people, not system accounts, with their
 * names and pictures); without it, /etc/passwd accounts from UID_MIN to UID_MAX with a real shell.
 * Pictures are taken only from AccountsService's own icon folder: the greeter cannot read home folders. */
#include "greeter.h"
#include <gio/gio.h>
#include <pwd.h>
#include <string.h>

#define ICON_DIR "/var/lib/AccountsService/icons/"

void fg_user_free(FgUser *user) {
    if (!user) return;
    g_free(user->name);
    g_free(user->real_name);
    g_free(user->icon);
    g_free(user->session);
    g_free(user);
}

static void login_defs(uid_t *min, uid_t *max) {
    *min = 1000;
    *max = 60000;
    g_autofree char *text = NULL;
    if (!g_file_get_contents("/etc/login.defs", &text, NULL, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        unsigned long value;
        if (sscanf(lines[i], " UID_MIN %lu", &value) == 1) *min = (uid_t)value;
        else if (sscanf(lines[i], " UID_MAX %lu", &value) == 1) *max = (uid_t)value;
    }
}

static gboolean real_shell(const char *shell) {
    if (!shell || !*shell) return TRUE; /* login(1) uses /bin/sh */
    return !g_str_has_suffix(shell, "/nologin") && !g_str_has_suffix(shell, "/false") &&
           !g_str_has_suffix(shell, "/git-shell");
}

/* A picture path is used only when it is a plain file inside AccountsService's folder, or one of the stock
 * faces GNOME's Settings offers (AccountsService points at those instead of copying them). */
static char *safe_icon(const char *path, const char *name) {
    g_autofree char *candidate = path && *path ? g_strdup(path) : g_strconcat(ICON_DIR, name, NULL);
    g_autofree char *canonical = g_canonicalize_filename(candidate, "/");
    if (!g_str_has_prefix(canonical, ICON_DIR) && !g_str_has_prefix(canonical, "/usr/share/pixmaps/faces/")) return NULL;
    if (!g_file_test(canonical, G_FILE_TEST_IS_REGULAR)) return NULL;
    return g_steal_pointer(&canonical);
}

static gboolean allowed(const char *name, uid_t uid, uid_t min, uid_t max, char **hidden) {
    if (!name || !*name || uid < min || uid > max || uid == 65534) return FALSE;
    if (hidden && g_strv_contains((const char *const *)hidden, name)) return FALSE;
    struct passwd *pw = getpwnam(name);
    return pw && pw->pw_uid == uid && real_shell(pw->pw_shell);
}

static GVariant *property(GDBusConnection *bus, const char *path, const char *name) {
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", path, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.freedesktop.Accounts.User", name), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL, NULL);
    if (!reply) return NULL;
    GVariant *value = NULL;
    g_variant_get(reply, "(v)", &value);
    return value;
}

static char *string_property(GDBusConnection *bus, const char *path, const char *name) {
    g_autoptr(GVariant) value = property(bus, path, name);
    return value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(value, NULL) : NULL;
}

static gboolean bool_property(GDBusConnection *bus, const char *path, const char *name) {
    g_autoptr(GVariant) value = property(bus, path, name);
    return value && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value);
}

static void from_accounts(GPtrArray *users, uid_t min, uid_t max, char **hidden) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) return;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts",
        "ListCachedUsers", NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
    if (!reply) return;
    g_autoptr(GVariantIter) iter = NULL;
    const char *path;
    g_variant_get(reply, "(ao)", &iter);
    while (g_variant_iter_next(iter, "&o", &path)) {
        g_autofree char *name = string_property(bus, path, "UserName");
        g_autoptr(GVariant) uid = property(bus, path, "Uid");
        if (!name || !uid || !g_variant_is_of_type(uid, G_VARIANT_TYPE_UINT64)) continue;
        if (bool_property(bus, path, "SystemAccount") || bool_property(bus, path, "Locked")) continue;
        if (!allowed(name, (uid_t)g_variant_get_uint64(uid), min, max, hidden)) continue;
        FgUser *user = g_new0(FgUser, 1);
        user->name = g_steal_pointer(&name);
        user->uid = (uid_t)g_variant_get_uint64(uid);
        user->real_name = string_property(bus, path, "RealName");
        g_autofree char *icon = string_property(bus, path, "IconFile");
        user->icon = safe_icon(icon, user->name);
        user->session = string_property(bus, path, "Session");
        if (!user->session || !*user->session) {
            g_free(user->session);
            user->session = string_property(bus, path, "XSession");
        }
        g_ptr_array_add(users, user);
    }
}

static void from_passwd(GPtrArray *users, uid_t min, uid_t max, char **hidden) {
    setpwent();
    struct passwd *pw;
    while ((pw = getpwent())) {
        if (!allowed(pw->pw_name, pw->pw_uid, min, max, hidden)) continue;
        FgUser *user = g_new0(FgUser, 1);
        user->name = g_strdup(pw->pw_name);
        user->uid = pw->pw_uid;
        /* The GECOS full name is the part before the first comma. */
        g_auto(GStrv) gecos = g_strsplit(pw->pw_gecos ? pw->pw_gecos : "", ",", 2);
        user->real_name = g_strdup(gecos[0]);
        user->icon = safe_icon(NULL, user->name);
        g_ptr_array_add(users, user);
    }
    endpwent();
}

static int by_name(gconstpointer a, gconstpointer b) {
    const FgUser *x = *(FgUser *const *)a, *y = *(FgUser *const *)b;
    return g_utf8_collate(x->real_name, y->real_name);
}

GPtrArray *fg_users_load(char **hidden) {
    uid_t min, max;
    login_defs(&min, &max);
    GPtrArray *users = g_ptr_array_new_with_free_func((GDestroyNotify)fg_user_free);
    from_accounts(users, min, max, hidden);
    if (users->len == 0) from_passwd(users, min, max, hidden);
    for (guint i = 0; i < users->len; i++) {
        FgUser *user = g_ptr_array_index(users, i);
        if (!user->real_name || !*user->real_name) {
            g_free(user->real_name);
            user->real_name = g_strdup(user->name);
        }
    }
    g_ptr_array_sort(users, by_name);
    return users;
}
