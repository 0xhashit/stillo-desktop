/* Saved browser passwords survive Stillo sessions.
 *
 * Chromium-based browsers encrypt saved logins with a key from the keyring (or a fixed key when they find none),
 * and delete the logins they cannot decrypt (seen on beast on 2026-12-10, see docs/KEYRING.md). The package
 * turns that deletion off with a browser policy (data/browser-policies). This file adds two guards at login:
 *
 * - a copy of every Chromium-family profile's login databases, taken before any browser starts, kept in
 *   $XDG_STATE_HOME/stillo/browser-logins (newest STILLO_LOGIN_BACKUPS per browser; only when they changed);
 * - the keyring: the Secret Service is started, and if the login keyring is locked the unlock prompt is shown,
 *   so browsers find their key instead of falling back to a different one.
 */
#define _POSIX_C_SOURCE 200809L
#include "stillo.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>

#define STILLO_LOGIN_BACKUPS 10

/* Profile folders under the person's config directory. */
static const char *const browsers[] = {"chromium", "google-chrome", "google-chrome-beta", "google-chrome-unstable",
    "BraveSoftware/Brave-Browser", "BraveSoftware/Brave-Browser-Beta", "vivaldi", "microsoft-edge", "opera", NULL};
static const char *const login_files[] = {"Login Data", "Login Data-journal", "Login Data-wal",
    "Login Data For Account", "Login Data For Account-journal", "Login Data For Account-wal", NULL};

/* The files that would be copied from one browser folder: Local State and each profile's login databases. */
static GPtrArray *browser_files(const char *root) {
    GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
    g_autofree char *state = g_build_filename(root, "Local State", NULL);
    g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
    if (!dir)
        return files;
    gboolean any_login = FALSE;
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        for (guint i = 0; login_files[i]; i++) {
            g_autofree char *file = g_build_filename(root, name, login_files[i], NULL);
            if (g_file_test(file, G_FILE_TEST_IS_REGULAR) && !g_file_test(file, G_FILE_TEST_IS_SYMLINK)) {
                g_ptr_array_add(files, g_build_filename(name, login_files[i], NULL));
                any_login = TRUE;
            }
        }
    }
    if (any_login && g_file_test(state, G_FILE_TEST_IS_REGULAR))
        g_ptr_array_add(files, g_strdup("Local State"));
    return files;
}

/* Size and change time of every file: a new copy is taken only when this differs from the last one. */
static char *files_signature(const char *root, GPtrArray *files) {
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    for (guint i = 0; i < files->len; i++) {
        g_autofree char *file = g_build_filename(root, files->pdata[i], NULL);
        GStatBuf st;
        if (g_stat(file, &st) != 0)
            continue;
        g_autofree char *line = g_strdup_printf("%s\t%lld\t%lld\n", (char *)files->pdata[i], (long long)st.st_size,
                                                (long long)st.st_mtime);
        g_checksum_update(sum, (const guchar *)line, -1);
    }
    return g_strdup(g_checksum_get_string(sum));
}

static gint newest_first(gconstpointer a, gconstpointer b) {
    return -strcmp(*(char *const *)a, *(char *const *)b);
}

static void remove_tree(const char *path) {
    g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            g_autofree char *child = g_build_filename(path, name, NULL);
            if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
                remove_tree(child);
            else
                g_unlink(child);
        }
    }
    g_rmdir(path);
}

/* Keep the newest copies; folder names are timestamps, so they sort by age. */
static void prune(const char *store, int keep) {
    g_autoptr(GDir) dir = g_dir_open(store, 0, NULL);
    if (!dir)
        return;
    g_autoptr(GPtrArray) copies = g_ptr_array_new_with_free_func(g_free);
    const char *name;
    while ((name = g_dir_read_name(dir)))
        if (g_ascii_isdigit(name[0]))
            g_ptr_array_add(copies, g_strdup(name));
    g_ptr_array_sort(copies, newest_first);
    for (guint i = keep; i < copies->len; i++) {
        g_autofree char *old = g_build_filename(store, copies->pdata[i], NULL);
        remove_tree(old);
    }
}

static gboolean copy_file(const char *from, const char *to) {
    g_autofree char *dir = g_path_get_dirname(to);
    if (g_mkdir_with_parents(dir, 0700) != 0)
        return FALSE;
    g_autoptr(GFile) source = g_file_new_for_path(from);
    g_autoptr(GFile) target = g_file_new_for_path(to);
    g_autoptr(GError) error = NULL;
    if (!g_file_copy(source, target, G_FILE_COPY_OVERWRITE | G_FILE_COPY_NOFOLLOW_SYMLINKS, NULL, NULL, NULL,
                     &error)) {
        g_warning("Browser login backup: %s: %s", from, error->message);
        return FALSE;
    }
    g_chmod(to, 0600);
    return TRUE;
}

/* Copies one browser's login databases. Returns TRUE when a new copy was written. */
static gboolean back_up_browser(const char *config, const char *state, const char *browser, const char *stamp) {
    g_autofree char *root = g_build_filename(config, browser, NULL);
    g_autoptr(GPtrArray) files = browser_files(root);
    if (files->len == 0)
        return FALSE;
    g_autofree char *slug = g_strdelimit(g_strdup(browser), "/", '-');
    g_autofree char *store = g_build_filename(state, "stillo", "browser-logins", slug, NULL);
    g_autofree char *last_file = g_build_filename(store, "last-signature", NULL);
    g_autofree char *signature = files_signature(root, files);
    g_autofree char *last = NULL;
    if (g_file_get_contents(last_file, &last, NULL, NULL) && g_str_equal(g_strstrip(last), signature))
        return FALSE;
    g_autofree char *target = g_build_filename(store, stamp, NULL);
    gboolean ok = TRUE;
    for (guint i = 0; i < files->len; i++) {
        g_autofree char *from = g_build_filename(root, files->pdata[i], NULL);
        g_autofree char *to = g_build_filename(target, files->pdata[i], NULL);
        ok = copy_file(from, to) && ok;
    }
    if (!ok) /* a partial copy does not count: the next login tries again */
        return FALSE;
    g_file_set_contents(last_file, signature, -1, NULL);
    prune(store, STILLO_LOGIN_BACKUPS);
    return TRUE;
}

int fg_back_up_browser_logins(const char *config, const char *state) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *stamp = g_date_time_format(now, "%Y-%m-%d_%H%M%S");
    g_autofree char *top = g_build_filename(state, "stillo", "browser-logins", NULL);
    g_mkdir_with_parents(top, 0700);
    g_chmod(top, 0700);
    int copied = 0;
    for (guint i = 0; browsers[i]; i++)
        copied += back_up_browser(config, state, browsers[i], stamp);
    return copied;
}

/* The Secret Service: D-Bus starts gnome-keyring when nothing owns the name. A locked default keyring gets its
 * unlock prompt now, before any browser asks for its key. Runs in its own thread so login never waits on it. */
#define SECRETS "org.freedesktop.secrets"
#define SECRET_PATH "/org/freedesktop/secrets"

static gpointer check_keyring(gpointer unused) {
    (void)unused;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus) {
        g_warning("Keyring check: no session bus: %s", error->message);
        return NULL;
    }
    g_autoptr(GVariant) alias = g_dbus_connection_call_sync(bus, SECRETS, SECRET_PATH, "org.freedesktop.Secret.Service",
        "ReadAlias", g_variant_new("(s)", "default"), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 25000, NULL, &error);
    if (!alias) {
        g_warning("Keyring check: the Secret Service is not available (%s). Browsers and apps cannot read "
                  "saved passwords in this session.", error->message);
        return NULL;
    }
    const char *collection = NULL;
    g_variant_get(alias, "(&o)", &collection);
    if (g_str_equal(collection, "/")) {
        /* No default keyring yet (a fresh account): the first app that stores a secret creates it. */
        return NULL;
    }
    g_autoptr(GVariant) locked = g_dbus_connection_call_sync(bus, SECRETS, collection,
        "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", "org.freedesktop.Secret.Collection", "Locked"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    if (!locked)
        return NULL;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(locked, "(v)", &value);
    if (!g_variant_get_boolean(value))
        return NULL;
    const char *objects[] = {collection, NULL};
    g_autoptr(GVariant) unlock = g_dbus_connection_call_sync(bus, SECRETS, SECRET_PATH,
        "org.freedesktop.Secret.Service", "Unlock", g_variant_new("(^ao)", objects), G_VARIANT_TYPE("(aoo)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
    if (!unlock) {
        g_warning("Keyring check: could not ask to unlock %s: %s", collection, error->message);
        return NULL;
    }
    const char *prompt = NULL;
    g_variant_get(unlock, "(@ao&o)", NULL, &prompt);
    if (!g_str_equal(prompt, "/")) /* shows "Unlock Login Keyring"; the answer goes to the keyring daemon */
        g_dbus_connection_call_sync(bus, SECRETS, prompt, "org.freedesktop.Secret.Prompt", "Prompt",
            g_variant_new("(s)", ""), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    return NULL;
}

void fg_guard_browser_logins(void) {
    int copied = fg_back_up_browser_logins(g_get_user_config_dir(), g_get_user_state_dir());
    if (copied)
        g_message("Saved a copy of %d browser login database folder(s) in %s/stillo/browser-logins", copied,
                  g_get_user_state_dir());
    g_thread_unref(g_thread_new("keyring-check", check_keyring, NULL));
}
