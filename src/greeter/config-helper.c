/* stillo-greeter-config: the only way Stillo Settings changes the login screen. It runs as root through
 * pkexec (polkit action org.stillo.greeter.configure, administrator password) and therefore trusts nothing it
 * is given: every key is on a fixed list with a fixed shape, pictures arrive already re-encoded as PNG on
 * stdin and are only checked for size and signature here (decoding happens later, unprivileged, in the
 * greeter), and every file is written to a temporary file in a root-owned folder and renamed into place.
 *
 *   stillo-greeter-config set KEY VALUE
 *   stillo-greeter-config set-image background|logo   < picture.png
 *   stillo-greeter-config reset-image background|logo
 *   stillo-greeter-config set-displays                < displays.conf
 *   stillo-greeter-config autologin USER SESSION
 *   stillo-greeter-config autologin-off
 *
 * Exit status 0 on success, 1 on a refused request, 2 on misuse. */
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef STILLO_LIBEXEC
#define STILLO_LIBEXEC "/usr/lib/stillo"
#endif
#ifndef CONFIG
#define CONFIG "/etc/stillo/greeter.conf"
#endif
#ifndef GREETER_DIR
#define GREETER_DIR "/etc/stillo/greeter"
#endif
#ifndef GREETD
#define GREETD "/etc/greetd/config.toml"
#endif
#define MARKER "# Managed by stillo-greeter-setup"
#define MAX_IMAGE (16 * 1024 * 1024)
#define MAX_TEXT (16 * 1024)

static int refuse(const char *why) {
    fprintf(stderr, "stillo-greeter-config: %s\n", why);
    return 1;
}

static gboolean matches(const char *pattern, const char *value) {
    return value && g_regex_match_simple(pattern, value, 0, 0);
}

/* The keys Settings may change, and what a valid value looks like. */
static const struct {
    const char *key, *pattern;
} keys[] = {
    {"appearance", "^(dark|light)$"},
    {"accent", "^#[0-9a-fA-F]{6}$"},
    {"clock-format", "^(24h|12h)$"},
    {"show-user-list", "^(true|false)$"},
    {"allow-manual-login", "^(true|false)$"},
    {"show-power-menu", "^(true|false)$"},
    {"large-text", "^(true|false)$"},
    {"high-contrast", "^(true|false)$"},
    {"reduce-motion", "^(true|false)$"},
    {"screen-reader", "^(true|false)$"},
    {"default-session", "^[A-Za-z0-9_.-]{1,64}$"},
    {"blank-after", "^([0-9]{1,3}|[0-2][0-9]{3}|3[0-5][0-9]{2}|3600)$"},
    {"keyboard-layouts", "^([a-z0-9_-]{1,32}(\\([a-z0-9_-]{1,48}\\))?;){0,7}([a-z0-9_-]{1,32}(\\([a-z0-9_-]{1,48}\\))?)?$"},
    {"hidden-users", "^([a-z_][a-z0-9_.-]{0,31};){0,63}([a-z_][a-z0-9_.-]{0,31})?$"},
};

/* Write data to path through a temporary file in the same root-owned folder, then rename it over. */
static gboolean write_file(const char *path, const char *data, gsize length, mode_t mode) {
    g_autofree char *dir = g_path_get_dirname(path);
    g_autofree char *template = g_build_filename(dir, ".stillo-XXXXXX", NULL);
    int fd = g_mkstemp_full(template, O_WRONLY | O_CLOEXEC, mode);
    if (fd < 0) return FALSE;
    gboolean ok = TRUE;
    for (gsize done = 0; ok && done < length;) {
        ssize_t n = write(fd, data + done, length - done);
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        if (ok) done += (gsize)n;
    }
    ok = ok && fchmod(fd, mode) == 0 && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (ok) ok = rename(template, path) == 0;
    if (!ok) g_unlink(template);
    return ok;
}

static gboolean ensure_dir(void) {
    struct stat st;
    if (g_mkdir_with_parents(GREETER_DIR, 0755) != 0) return FALSE;
    /* The folder must be root's and not writable by others, or a file put there could be swapped. */
    return lstat(GREETER_DIR, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022);
}

static GKeyFile *load_config(void) {
    GKeyFile *key = g_key_file_new();
    g_key_file_load_from_file(key, CONFIG, G_KEY_FILE_KEEP_COMMENTS, NULL);
    return key;
}

static gboolean save_config(GKeyFile *key) {
    gsize length = 0;
    g_autofree char *data = g_key_file_to_data(key, &length, NULL);
    g_mkdir_with_parents("/etc/stillo", 0755);
    return data && write_file(CONFIG, data, length, 0644);
}

static int set_key(const char *key, const char *value) {
    for (gsize i = 0; i < G_N_ELEMENTS(keys); i++) {
        if (!g_str_equal(keys[i].key, key)) continue;
        if (!matches(keys[i].pattern, value)) return refuse("that value is not allowed for this setting");
        g_autoptr(GKeyFile) config = load_config();
        g_key_file_set_string(config, "Greeter", key, value);
        return save_config(config) ? 0 : refuse("cannot write " CONFIG);
    }
    return refuse("unknown setting");
}

static char *read_stdin(gsize limit, gsize *length) {
    GByteArray *bytes = g_byte_array_new();
    guint8 buffer[65536];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (bytes->len + (gsize)n > limit) { g_byte_array_unref(bytes); return NULL; }
        g_byte_array_append(bytes, buffer, (guint)n);
    }
    *length = bytes->len;
    g_byte_array_append(bytes, (const guint8 *)"", 1);
    return (char *)g_byte_array_free(bytes, FALSE);
}

static int set_image(const char *which, gboolean reset) {
    if (!g_str_equal(which, "background") && !g_str_equal(which, "logo")) return refuse("unknown picture");
    if (!ensure_dir()) return refuse("the folder " GREETER_DIR " is not safe to write");
    g_autofree char *path = g_strdup_printf(GREETER_DIR "/%s.png", which);
    g_autoptr(GKeyFile) config = load_config();
    if (reset) {
        g_unlink(path);
        g_key_file_set_string(config, "Greeter", which, "");
        return save_config(config) ? 0 : refuse("cannot write " CONFIG);
    }
    gsize length = 0;
    g_autofree char *data = read_stdin(MAX_IMAGE, &length);
    static const char png[] = "\x89PNG\r\n\x1a\n";
    if (!data || length < 64 || memcmp(data, png, 8) != 0) return refuse("expected a PNG picture of at most 16 MB");
    if (!write_file(path, data, length, 0644)) return refuse("cannot save the picture");
    g_key_file_set_string(config, "Greeter", which, path);
    return save_config(config) ? 0 : refuse("cannot write " CONFIG);
}

/* displays.conf: one line per connector, as stillo-greeter-compositor reads it. */
static int set_displays(void) {
    if (!ensure_dir()) return refuse("the folder " GREETER_DIR " is not safe to write");
    gsize length = 0;
    g_autofree char *data = read_stdin(MAX_TEXT, &length);
    if (!data) return refuse("the display layout is too long");
    g_auto(GStrv) lines = g_strsplit(data, "\n", 33);
    g_autoptr(GString) out = g_string_new("# Written by Stillo Settings > Login Screen. One line per display.\n");
    const char *line_pattern = "^[A-Za-z0-9_-]{1,31}( (mode=[0-9]{1,5}x[0-9]{1,5}(@[0-9]{1,3}(\\.[0-9]{1,3})?)?"
                               "|position=-?[0-9]{1,5},-?[0-9]{1,5}|scale=[0-9](\\.[0-9]{1,3})?|primary|disabled))*$";
    for (int i = 0; lines[i]; i++) {
        g_strstrip(lines[i]);
        if (!*lines[i] || lines[i][0] == '#') continue;
        if (!matches(line_pattern, lines[i])) return refuse("a display line is not valid");
        g_string_append_printf(out, "%s\n", lines[i]);
    }
    return write_file(GREETER_DIR "/displays.conf", out->str, out->len, 0644) ? 0 : refuse("cannot save the display layout");
}

static gboolean session_exists(const char *id) {
    const char *dirs[] = {"/usr/share/wayland-sessions", "/usr/share/xsessions", "/usr/local/share/wayland-sessions",
                          "/usr/local/share/xsessions"};
    for (gsize i = 0; i < G_N_ELEMENTS(dirs); i++) {
        g_autofree char *path = g_strdup_printf("%s/%s.desktop", dirs[i], id);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) return TRUE;
    }
    return FALSE;
}

static unsigned long uid_min(void) {
    unsigned long min = 1000;
    g_autofree char *text = NULL;
    if (g_file_get_contents("/etc/login.defs", &text, NULL, NULL)) {
        g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
        for (int i = 0; lines[i]; i++) sscanf(lines[i], " UID_MIN %lu", &min);
    }
    return min < 1000 ? 1000 : min;
}

/* Rewrite greetd's configuration with or without [initial_session]. Only a file stillo-greeter-setup wrote is
 * changed; another greetd setup is left to its owner. */
static gboolean write_greetd(const char *user) {
    g_autofree char *current = NULL;
    if (!g_file_get_contents(GREETD, &current, NULL, NULL) || !strstr(current, MARKER)) return FALSE;
    char *initial = strstr(current, "\n[initial_session]");
    if (initial) *initial = 0;
    g_autoptr(GString) out = g_string_new(current);
    if (!g_str_has_suffix(out->str, "\n")) g_string_append_c(out, '\n');
    if (user) {
        g_string_append_printf(out,
                               "\n[initial_session]\n# Automatic login once per boot; logging out shows the login screen.\n"
                               "command = \"%s/stillo-greeter-run autologin\"\nuser = \"%s\"\n",
                               STILLO_LIBEXEC, user);
    }
    return write_file(GREETD, out->str, out->len, 0644);
}

static int autologin(const char *user, const char *session) {
    if (!user) {
        g_unlink(GREETER_DIR "/autologin");
        if (!write_greetd(NULL)) return refuse("greetd is not set up by stillo-greeter-setup");
        return 0;
    }
    if (!matches("^[a-z_][a-z0-9_.-]{0,31}$", user)) return refuse("not a user name");
    if (!matches("^[A-Za-z0-9_.-]{1,64}$", session) || !session_exists(session)) return refuse("no such session");
    struct passwd *pw = getpwnam(user);
    if (!pw || pw->pw_uid == 0 || pw->pw_uid < uid_min()) return refuse("automatic login is only for people's accounts");
    if (!ensure_dir()) return refuse("the folder " GREETER_DIR " is not safe to write");
    g_autofree char *line = g_strdup_printf("# Written by Stillo Settings > Login Screen.\nsession=%s\n", session);
    if (!write_file(GREETER_DIR "/autologin", line, strlen(line), 0644)) return refuse("cannot save the session");
    if (!write_greetd(user)) {
        g_unlink(GREETER_DIR "/autologin");
        return refuse("greetd is not set up by stillo-greeter-setup; run: sudo stillo-greeter-setup enable");
    }
    return 0;
}

int main(int argc, char **argv) {
    umask(022);
    if (geteuid() != 0) return refuse("run through pkexec");
    if (argc == 4 && g_str_equal(argv[1], "set")) return set_key(argv[2], argv[3]);
    if (argc == 3 && g_str_equal(argv[1], "set-image")) return set_image(argv[2], FALSE);
    if (argc == 3 && g_str_equal(argv[1], "reset-image")) return set_image(argv[2], TRUE);
    if (argc == 2 && g_str_equal(argv[1], "set-displays")) return set_displays();
    if (argc == 4 && g_str_equal(argv[1], "autologin")) return autologin(argv[2], argv[3]);
    if (argc == 2 && g_str_equal(argv[1], "autologin-off")) return autologin(NULL, NULL);
    fprintf(stderr, "Usage: stillo-greeter-config set KEY VALUE | set-image|reset-image background|logo |"
                    " set-displays | autologin USER SESSION | autologin-off\n");
    return 2;
}
