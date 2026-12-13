/* Settings > Backup: file backups and system restore points, when the optional stillo-backup package is
 * installed.
 *
 * File backups: the page reads and writes the same key files as stillo-backup (src/backup/engine.h):
 *   ~/.config/stillo/backup.ini       [backup] repository, disk-uuid, disk-folder, disk-name, encrypt, compression,
 *                                     schedule, on-battery, folders, exclude
 *   ~/.local/state/stillo/backup.ini  [status] running, pid, phase, fraction, bytes-done, bytes-total, seconds-left,
 *                                     last-success, last-error, last-warning, backups, disk-free
 * Choosing a disk runs `stillo-backup --setup FOLDER --encrypt yes|no --compression MODE` with the password on its
 * stdin; it makes the restic repository (or opens one that is there) and keeps the password in the keyring.
 * Back Up Now starts the user unit stillo-backup-now.service, so the backup goes on when Settings closes.
 *
 * Restore points: /usr/lib/stillo/stillo-backup-helper status/list, and `set` through pkexec
 * (polkit action org.stillo.backup.restore-points). Going back to one happens in the Backups app. */
#include "settings.h"

#include <errno.h>
#include <signal.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/statvfs.h>

#define HELPER STILLO_LIBEXEC "/stillo-backup-helper"
#define GROUP "backup"

gboolean fg_backup_available(void) {
    static int known = -1;
    if (known < 0) {
        g_autofree char *app = g_find_program_in_path("stillo-backup");
        known = app && g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE);
    }
    return known;
}

/* ---- the two key files ------------------------------------------------------------------------------------------ */

static char *config_path(void) { return g_build_filename(g_get_user_config_dir(), "stillo", "backup.ini", NULL); }
static char *state_path(void) { return g_build_filename(g_get_user_state_dir(), "stillo", "backup.ini", NULL); }

static GKeyFile *load(char *(*path)(void)) {
    GKeyFile *k = g_key_file_new();
    g_autofree char *file = path();
    g_key_file_load_from_file(k, file, G_KEY_FILE_KEEP_COMMENTS, NULL);
    return k;
}

static void save_config(GKeyFile *k) {
    g_autofree char *file = config_path();
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    g_autoptr(GError) error = NULL;
    if (!g_key_file_save_to_file(k, file, &error))
        fg_error(error->message);
}

static char *cfg_str(GKeyFile *k, const char *key, const char *fallback) {
    char *v = g_key_file_get_string(k, GROUP, key, NULL);
    if (v && *v)
        return v;
    g_free(v);
    return g_strdup(fallback);
}

static gboolean cfg_bool(GKeyFile *k, const char *key, gboolean fallback) {
    return g_key_file_has_key(k, GROUP, key, NULL) ? g_key_file_get_boolean(k, GROUP, key, NULL) : fallback;
}

/* Folders and exclusions as stillo-backup reads them, with its defaults when the file has none. */
static char **cfg_list(GKeyFile *k, const char *key) {
    if (g_key_file_has_key(k, GROUP, key, NULL))
        return g_key_file_get_string_list(k, GROUP, key, NULL, NULL);
    const char *home = g_get_home_dir();
    if (g_str_equal(key, "folders"))
        return g_strdupv((char *[]){(char *)home, NULL});
    g_autofree char *cache = g_build_filename(home, ".cache", NULL);
    g_autofree char *trash = g_build_filename(home, ".local", "share", "Trash", NULL);
    g_autofree char *flatpak = g_build_filename(home, ".var", "app", "*", "cache", NULL);
    g_autofree char *steam = g_build_filename(home, ".local", "share", "Steam", "steamapps", NULL);
    g_autofree char *containers = g_build_filename(home, ".local", "share", "containers", NULL);
    return g_strdupv((char *[]){cache, trash, flatpak, steam, containers, "*.tmp", NULL});
}

static gboolean configured(GKeyFile *k) {
    return g_key_file_has_key(k, GROUP, "repository", NULL) || g_key_file_has_key(k, GROUP, "disk-uuid", NULL);
}

static char *pretty_path(const char *path) {
    const char *home = g_get_home_dir();
    if (g_str_equal(path, home))
        return g_strdup("Home folder");
    if (g_str_has_prefix(path, home) && path[strlen(home)] == '/')
        return g_strdup_printf("~%s", path + strlen(home));
    return g_strdup(path);
}

static char *when(gint64 t) {
    if (t <= 0)
        return g_strdup("never");
    g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(t);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    gint64 secs = g_date_time_difference(now, then) / G_TIME_SPAN_SECOND;
    if (secs < 60)
        return g_strdup("just now");
    if (secs < 3600)
        return g_strdup_printf(secs < 120 ? "%d minute ago" : "%d minutes ago", (int)(secs / 60));
    g_autofree char *clock = g_date_time_format(then, "%H:%M");
    gboolean same_year = g_date_time_get_year(then) == g_date_time_get_year(now);
    int dt = g_date_time_get_day_of_year(then), dn = g_date_time_get_day_of_year(now);
    if (same_year && dt == dn)
        return g_strdup_printf("today at %s", clock);
    if (same_year && dt == dn - 1)
        return g_strdup_printf("yesterday at %s", clock);
    return g_date_time_format(then, same_year ? "%-d %B at %H:%M" : "%-d %B %Y");
}

/* ---- page state ------------------------------------------------------------------------------------------------- */

static char *sub;                 /* NULL, "disk" or "skipped" */
static char *chosen;              /* the disk subpage: the folder chosen for backups */
static char *chosen_name;
static gboolean chosen_has_backup; /* a backup is there already: ask for its password only */
static gboolean want_encrypt = TRUE;
static char *want_compression;
static GtkWidget *pw_entry, *pw_again, *pw_hint, *use_button;
static GtkWidget *status_title, *status_detail, *status_bar; /* weak */
static gboolean was_running;
static guint poll_source;

static struct {
    gboolean running;
    char *what;
    double fraction;
    char *text, *error;
} job;

static void back_to_page(void) {
    g_clear_pointer(&sub, g_free);
}

static void open_sub(const char *s) {
    g_free(sub);
    sub = g_strdup(s);
    fg_rebuild();
}

static GtkWidget *button(const char *text, GCallback cb, gpointer data, gboolean suggested) {
    GtkWidget *b = gtk_button_new_with_label(text);
    if (suggested)
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "suggested-action");
    if (cb)
        g_signal_connect(b, "clicked", cb, data);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    return b;
}

static gboolean pid_alive(gint64 pid) {
    g_autofree char *proc = g_strdup_printf("/proc/%" G_GINT64_FORMAT, pid);
    return pid > 1 && g_file_test(proc, G_FILE_TEST_EXISTS);
}

static gboolean backup_running(GKeyFile *s) {
    return g_key_file_get_boolean(s, "status", "running", NULL) && pid_alive(g_key_file_get_int64(s, "status", "pid", NULL));
}

/* ---- jobs: stillo-backup --setup, and the restore point helper through pkexec ------------------------------------ */

static void job_end(const char *error) {
    job.running = FALSE;
    g_free(job.error);
    job.error = g_strdup(error);
    gboolean setup = g_strcmp0(job.what, "setup") == 0;
    if (setup && !error) {
        /* The disk is ready: back to the page, and the first backup starts. */
        g_clear_pointer(&sub, g_free);
        g_clear_pointer(&chosen, g_free);
        const char *argv[] = {"systemctl", "--user", "start", "--no-block", "stillo-backup-now.service", NULL};
        g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL);
    }
    fg_rebuild();
}

static void job_line(GObject *src, GAsyncResult *res, gpointer data) {
    GSubprocess *p = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
    if (!line) {
        g_subprocess_wait(p, NULL, NULL);
        int status = g_subprocess_get_if_exited(p) ? g_subprocess_get_exit_status(p) : -1;
        if (job.running)
            job_end(status == 0 ? NULL
                    : status == 126 || status == 127 ? "Nothing was changed: an administrator's password is needed."
                                                     : "The backup helper stopped unexpectedly.");
        g_object_unref(p), g_object_unref(src);
        return;
    }
    if (g_str_has_prefix(line, "PROGRESS ")) {
        char *rest = NULL;
        job.fraction = CLAMP(g_ascii_strtod(line + 9, &rest), 0, 1);
        g_free(job.text);
        job.text = g_strdup(rest && *rest ? rest + 1 : "");
    } else if (g_str_equal(line, "DONE")) {
        job_end(NULL);
    } else if (g_str_has_prefix(line, "ERROR ")) {
        job_end(line + 6);
    }
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, job_line, p);
}

static void start_job(const char *what, const char *const *argv, const char *input) {
    if (job.running)
        return;
    g_autoptr(GError) error = NULL;
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE |
                             (input ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0);
    GSubprocess *p = g_subprocess_newv(argv, flags, &error);
    if (!p) {
        fg_error(error->message);
        return;
    }
    if (input) {
        GOutputStream *in = g_subprocess_get_stdin_pipe(p);
        g_output_stream_write_all(in, input, strlen(input), NULL, NULL, NULL);
        g_output_stream_write_all(in, "\n", 1, NULL, NULL, NULL);
        g_output_stream_close(in, NULL, NULL);
    }
    job.running = TRUE;
    g_clear_pointer(&job.error, g_free);
    g_free(job.what);
    job.what = g_strdup(what);
    job.fraction = 0.05;
    g_free(job.text);
    job.text = g_strdup(g_str_equal(what, "setup") ? "Preparing the disk" : "Waiting for permission");
    GDataInputStream *out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(p));
    g_data_input_stream_read_line_async(out, G_PRIORITY_DEFAULT, NULL, job_line, p);
    fg_rebuild();
}

static void helper_set(const char *key, const char *value) {
    const char *argv[] = {"pkexec", HELPER, "set", key, value, NULL};
    start_job("set", argv, NULL);
}

static GHashTable *helper_status(void) {
    GHashTable *h = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (fg_indexing())
        return h;
    const char *argv[] = {HELPER, "status", NULL};
    g_autofree char *out = NULL;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL);
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *eq = strchr(lines[i], '=');
        if (eq) {
            *eq = '\0';
            g_hash_table_replace(h, g_strdup(lines[i]), g_strdup(eq + 1));
        }
    }
    return h;
}

/* ---- the status row ---------------------------------------------------------------------------------------------- */

static void back_up_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {"systemctl", "--user", "start", "--no-block", "stillo-backup-now.service", NULL};
    int status = 1;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL,
                 NULL, NULL, NULL, &status, NULL);
    if (!g_spawn_check_wait_status(status, NULL)) {
        const char *run[] = {"stillo-backup", "--run", NULL};
        g_spawn_async(NULL, (char **)run, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
    }
    was_running = FALSE;
    g_timeout_add(600, (GSourceFunc)(void (*)(void))fg_rebuild, NULL);
}

static void stop_backup(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    g_autoptr(GKeyFile) s = load(state_path);
    gint64 pid = g_key_file_get_int64(s, "status", "pid", NULL);
    if (pid_alive(pid))
        kill((pid_t)pid, SIGTERM);
}

static void open_app(GtkButton *b, gpointer page) {
    (void)b;
    const char *argv[] = {"stillo-backup", page ? "--page" : NULL, page, NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
}

static char *running_title(GKeyFile *s) {
    g_autofree char *phase = g_key_file_get_string(s, "status", "phase", NULL);
    double f = g_key_file_get_double(s, "status", "fraction", NULL);
    if (g_strcmp0(phase, "thinning") == 0)
        return g_strdup("Tidying up older backups");
    if (g_strcmp0(phase, "copying") == 0)
        return g_strdup_printf("Backing up — %d %%", (int)(f * 100 + 0.5));
    return g_strdup("Preparing the backup");
}

static char *running_detail(GKeyFile *s) {
    gint64 done = g_key_file_get_int64(s, "status", "bytes-done", NULL);
    gint64 total = g_key_file_get_int64(s, "status", "bytes-total", NULL);
    gint64 left = g_key_file_get_int64(s, "status", "seconds-left", NULL);
    if (!total)
        return g_strdup("Looking for what changed since the last backup");
    g_autofree char *a = g_format_size(done), *b = g_format_size(total);
    g_autofree char *eta = left > 90 ? g_strdup_printf(" · about %d minutes left", (int)(left / 60 + 1))
                           : left > 0 ? g_strdup(" · less than 2 minutes left")
                                      : g_strdup("");
    return g_strdup_printf("%s of %s%s", a, b, eta);
}

/* While Settings > Backup is shown, a running backup's progress is read every second. */
static gboolean poll(gpointer d) {
    (void)d;
    if (fg_settings_page != BACKUP) {
        poll_source = 0;
        return G_SOURCE_REMOVE;
    }
    g_autoptr(GKeyFile) s = load(state_path);
    gboolean running = backup_running(s);
    if (running != was_running) {
        was_running = running;
        if (!sub && !job.running)
            fg_rebuild();
        return G_SOURCE_CONTINUE;
    }
    if (running && status_title && status_detail) {
        g_autofree char *t = running_title(s), *dt = running_detail(s);
        gtk_label_set_text(GTK_LABEL(status_title), t);
        gtk_label_set_text(GTK_LABEL(status_detail), dt);
        if (status_bar)
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(status_bar), g_key_file_get_double(s, "status", "fraction", NULL));
    }
    return G_SOURCE_CONTINUE;
}

/* A row whose title and detail change while it is shown. */
static GtkWidget *status_row(GtkWidget *card, GtkWidget *tile, const char *title, const char *detail, GtkWidget *trailing) {
    GtkWidget *row = fg_icon_row(card, tile, title, detail, trailing, FALSE);
    GList *kids = gtk_container_get_children(GTK_CONTAINER(row));
    for (GList *l = kids; l; l = l->next) {
        if (GTK_IS_BOX(l->data) && gtk_widget_get_valign(l->data) == GTK_ALIGN_CENTER &&
            gtk_orientable_get_orientation(GTK_ORIENTABLE(l->data)) == GTK_ORIENTATION_VERTICAL) {
            GList *labels = gtk_container_get_children(GTK_CONTAINER(l->data));
            if (labels) {
                status_title = labels->data;
                g_object_add_weak_pointer(G_OBJECT(status_title), (gpointer *)&status_title);
            }
            if (labels && labels->next) {
                status_detail = labels->next->data;
                g_object_add_weak_pointer(G_OBJECT(status_detail), (gpointer *)&status_detail);
            }
            g_list_free(labels);
        }
    }
    g_list_free(kids);
    return row;
}

/* ---- choosing a disk ---------------------------------------------------------------------------------------------- */

static char *backup_folder_on(const char *mount) {
    g_autofree char *name = g_strdup_printf("%s-%s", g_get_host_name(), g_get_user_name());
    return g_build_filename(mount, "Stillo Backups", name, NULL);
}

static void choose(const char *folder, const char *name) {
    g_free(chosen), g_free(chosen_name);
    chosen = g_strdup(folder);
    chosen_name = g_strdup(name);
    g_autofree char *cfg = g_build_filename(folder, "config", NULL);
    chosen_has_backup = g_file_test(cfg, G_FILE_TEST_EXISTS);
    fg_rebuild();
}

static void disk_clicked(GtkButton *b, gpointer d) {
    (void)d;
    choose(g_object_get_data(G_OBJECT(b), "folder"), g_object_get_data(G_OBJECT(b), "name"));
}

static void volume_mounted(GObject *src, GAsyncResult *res, gpointer d) {
    (void)d;
    g_autoptr(GError) error = NULL;
    if (!g_volume_mount_finish(G_VOLUME(src), res, &error)) {
        fg_error(error->message);
        return;
    }
    g_autoptr(GMount) m = g_volume_get_mount(G_VOLUME(src));
    g_autoptr(GFile) root = m ? g_mount_get_root(m) : NULL;
    g_autofree char *path = root ? g_file_get_path(root) : NULL;
    g_autofree char *name = g_volume_get_name(G_VOLUME(src));
    if (path) {
        g_autofree char *folder = backup_folder_on(path);
        choose(folder, name);
    }
}

static void volume_clicked(GtkButton *b, gpointer d) {
    (void)d;
    GVolume *v = g_object_get_data(G_OBJECT(b), "volume");
    g_autoptr(GMountOperation) op = gtk_mount_operation_new(fg_settings_window);
    g_volume_mount(v, G_MOUNT_MOUNT_NONE, op, NULL, volume_mounted, NULL);
}

static void other_folder(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    GtkFileChooserNative *c = gtk_file_chooser_native_new("Back Up To", fg_settings_window, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                                          "Choose", "Cancel");
    gtk_file_chooser_set_create_folders(GTK_FILE_CHOOSER(c), TRUE);
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(c)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(c));
        g_autofree char *name = path ? g_path_get_basename(path) : NULL;
        if (path)
            choose(path, name);
    }
    g_object_unref(c);
}

static void encrypt_toggled(GtkSwitch *sw, GParamSpec *p, gpointer d) {
    (void)p, (void)d;
    want_encrypt = gtk_switch_get_active(sw);
    fg_rebuild();
}

static void check_password(void) {
    if (!use_button)
        return;
    const char *a = pw_entry ? gtk_entry_get_text(GTK_ENTRY(pw_entry)) : "";
    const char *b = pw_again ? gtk_entry_get_text(GTK_ENTRY(pw_again)) : a;
    gboolean ok = !want_encrypt || (chosen_has_backup ? *a != '\0' : strlen(a) >= 8 && g_str_equal(a, b));
    gtk_widget_set_sensitive(use_button, ok && !job.running);
    if (pw_hint && want_encrypt && !chosen_has_backup) {
        const char *hint = strlen(a) == 0     ? "At least 8 characters. Without this password the backups cannot be read, "
                                                "so keep it somewhere safe."
                           : strlen(a) < 8    ? "At least 8 characters."
                           : !g_str_equal(a, b) ? "The two passwords are not the same yet."
                                                : "Keep this password somewhere safe: Stillo remembers it in your keyring.";
        gtk_label_set_text(GTK_LABEL(pw_hint), hint);
    }
}

static void password_changed(GtkEditable *e, gpointer d) {
    (void)e, (void)d;
    check_password();
}

static void compression_changed(GtkComboBox *c, gpointer d) {
    (void)d;
    g_free(want_compression);
    want_compression = g_strdup(gtk_combo_box_get_active_id(c));
}

static void owned_then_setup(void);

static void use_disk(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    if (!chosen)
        return;
    /* A disk formatted for Linux is mounted with a folder only root can write to: let the helper make our folder. */
    if (g_mkdir_with_parents(chosen, 0700) != 0 && errno == EACCES) {
        const char *argv[] = {"pkexec", HELPER, "own-folder", chosen, NULL};
        start_job("own-folder", argv, NULL);
        return;
    }
    owned_then_setup();
}

static void owned_then_setup(void) {
    const char *argv[] = {"stillo-backup", "--setup",       chosen, "--encrypt", want_encrypt ? "yes" : "no",
                          "--compression", want_compression ? want_compression : "auto", NULL};
    g_autofree char *pw = want_encrypt && pw_entry ? g_strdup(gtk_entry_get_text(GTK_ENTRY(pw_entry))) : NULL;
    g_autofree char *found = g_find_program_in_path("stillo-backup");
    argv[0] = found ? found : "stillo-backup";
    start_job("setup", argv, pw ? pw : "");
}

static GtkWidget *compression_combo(const char *current) {
    GtkWidget *c = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), "auto", "Fast");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), "max", "Smallest");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), "off", "Off");
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(c), current ? current : "auto");
    atk_object_set_name(gtk_widget_get_accessible(c), "Compression");
    return c;
}

static void disk_page(GtkWidget *body, GKeyFile *k) {
    fg_detail_header("Backup Disk", back_to_page);
    GtkWidget *card = fg_group(body, "Disks");
    int n = 0;
    if (!fg_indexing()) {
        GVolumeMonitor *mon = g_volume_monitor_get();
        GList *mounts = g_volume_monitor_get_mounts(mon);
        g_autoptr(GHashTable) seen = g_hash_table_new(g_int64_hash, g_int64_equal);
        static gint64 devs[64];
        int ndev = 0;
        for (GList *l = mounts; l; l = l->next) {
            GMount *m = l->data;
            if (g_mount_is_shadowed(m))
                continue;
            g_autoptr(GFile) root = g_mount_get_root(m);
            g_autofree char *path = g_file_get_path(root);
            if (!path || g_str_equal(path, "/") || g_str_has_prefix(path, "/boot") || g_str_equal(path, "/home") ||
                g_str_has_prefix(path, "/run/user/"))
                continue;
            struct statvfs st;
            GStatBuf sb;
            if (statvfs(path, &st) != 0 || g_stat(path, &sb) != 0)
                continue;
            /* The same disk mounted twice (a bind mount) is listed once. */
            if (g_hash_table_contains(seen, &(gint64){(gint64)sb.st_dev}) || ndev >= 64)
                continue;
            devs[ndev] = (gint64)sb.st_dev;
            g_hash_table_add(seen, &devs[ndev++]);
            g_autofree char *name = g_mount_get_name(m);
            g_autofree char *free_s = g_format_size((guint64)st.f_bavail * st.f_frsize);
            g_autofree char *size_s = g_format_size((guint64)st.f_blocks * st.f_frsize);
            g_autofree char *folder = backup_folder_on(path);
            g_autofree char *cfg = g_build_filename(folder, "config", NULL);
            gboolean has = g_file_test(cfg, G_FILE_TEST_EXISTS);
            g_autofree char *detail = g_strdup_printf("%s free of %s%s", free_s, size_s, has ? " · Has backups of this computer" : "");
            gboolean is = g_strcmp0(chosen, folder) == 0;
            GtkWidget *row = fg_icon_row(card, fg_tile("drive-removable-media-symbolic", is ? "active" : "blue"), name, detail,
                                         fg_check(is), TRUE);
            g_object_set_data_full(G_OBJECT(row), "folder", g_strdup(folder), g_free);
            g_object_set_data_full(G_OBJECT(row), "name", g_strdup(name), g_free);
            g_signal_connect(row, "clicked", G_CALLBACK(disk_clicked), NULL);
            n++;
        }
        g_list_free_full(mounts, g_object_unref);
        /* Disks that are plugged in but not mounted. */
        GList *volumes = g_volume_monitor_get_volumes(mon);
        for (GList *l = volumes; l; l = l->next) {
            GVolume *v = l->data;
            g_autoptr(GMount) m = g_volume_get_mount(v);
            if (m || !g_volume_can_mount(v))
                continue;
            g_autofree char *name = g_volume_get_name(v);
            GtkWidget *row = fg_icon_row(card, fg_tile("drive-removable-media-symbolic", NULL), name,
                                         "Not mounted: choose it to mount it", fg_chevron(), TRUE);
            g_object_set_data_full(G_OBJECT(row), "volume", g_object_ref(v), g_object_unref);
            g_signal_connect(row, "clicked", G_CALLBACK(volume_clicked), NULL);
            n++;
        }
        g_list_free_full(volumes, g_object_unref);
        g_object_unref(mon);
    }
    if (!n)
        fg_icon_row(card, fg_tile("drive-removable-media-symbolic", NULL), "Connect a disk",
                    "An external disk or a second disk in this computer keeps your backups safe when this one fails.", NULL,
                    FALSE);
    gboolean other = chosen && !g_str_has_suffix(chosen, g_get_user_name());
    GtkWidget *row = fg_icon_row(card, fg_tile("folder-symbolic", other ? "active" : "gray"), "Another Folder…",
                                 other ? chosen : "A network share or any folder you choose", fg_chevron(), TRUE);
    if (row)
        g_signal_connect(row, "clicked", G_CALLBACK(other_folder), NULL);

    if (!chosen)
        return;
    g_autofree char *head = g_strdup_printf("Back up to %s", chosen_name ? chosen_name : chosen);
    card = fg_group(body, head);
    pw_entry = pw_again = pw_hint = NULL;
    if (chosen_has_backup) {
        fg_icon_row(card, fg_tile("document-open-recent-symbolic", "blue"), "This disk has backups of this computer",
                    "They are kept, and new backups join them. If they are encrypted, enter their password.", NULL, FALSE);
    }
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), want_encrypt);
    g_signal_connect(sw, "notify::active", G_CALLBACK(encrypt_toggled), NULL);
    fg_icon_row(card, fg_tile("channel-secure-symbolic", "blue"), "Encrypt backups",
                "Nobody can read the disk without the password (AES-256).", sw, FALSE);
    if (want_encrypt) {
        pw_entry = gtk_entry_new();
        gtk_entry_set_visibility(GTK_ENTRY(pw_entry), FALSE);
        gtk_entry_set_input_purpose(GTK_ENTRY(pw_entry), GTK_INPUT_PURPOSE_PASSWORD);
        gtk_widget_set_size_request(pw_entry, 240, -1);
        g_signal_connect(pw_entry, "changed", G_CALLBACK(password_changed), NULL);
        fg_row(card, chosen_has_backup ? "Password of the backups" : "Password", NULL, pw_entry);
        if (!chosen_has_backup) {
            pw_again = gtk_entry_new();
            gtk_entry_set_visibility(GTK_ENTRY(pw_again), FALSE);
            gtk_entry_set_input_purpose(GTK_ENTRY(pw_again), GTK_INPUT_PURPOSE_PASSWORD);
            gtk_widget_set_size_request(pw_again, 240, -1);
            g_signal_connect(pw_again, "changed", G_CALLBACK(password_changed), NULL);
            fg_row(card, "Password again", NULL, pw_again);
            pw_hint = gtk_label_new(NULL);
            gtk_label_set_xalign(GTK_LABEL(pw_hint), 0);
            gtk_label_set_line_wrap(GTK_LABEL(pw_hint), TRUE);
            gtk_style_context_add_class(gtk_widget_get_style_context(pw_hint), "fg-detail");
            GtkWidget *hold = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_style_context_add_class(gtk_widget_get_style_context(hold), "fg-row");
            gtk_box_pack_start(GTK_BOX(hold), pw_hint, TRUE, TRUE, 0);
            fg_card_add(card, hold);
        }
    }
    g_autofree char *current = cfg_str(k, "compression", "auto");
    if (!want_compression)
        want_compression = g_strdup(current);
    GtkWidget *combo = compression_combo(want_compression);
    g_signal_connect(combo, "changed", G_CALLBACK(compression_changed), NULL);
    fg_icon_row(card, fg_tile("package-x-generic-symbolic", "indigo"), "Compression",
                "Fast saves space with little work. Smallest saves more, and takes longer.", combo, FALSE);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(bar, 6);
    if (job.running) {
        GtkWidget *spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        gtk_box_pack_start(GTK_BOX(bar), spin, FALSE, FALSE, 0);
        GtkWidget *l = gtk_label_new(job.text);
        gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-detail");
        gtk_box_pack_start(GTK_BOX(bar), l, FALSE, FALSE, 0);
    } else if (job.error && (g_strcmp0(job.what, "setup") == 0 || g_strcmp0(job.what, "own-folder") == 0)) {
        GtkWidget *l = gtk_label_new(job.error);
        gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-problem");
        gtk_box_pack_start(GTK_BOX(bar), l, TRUE, TRUE, 0);
    }
    use_button = button(chosen_has_backup ? "Use Disk" : "Use Disk and Back Up", G_CALLBACK(use_disk), NULL, TRUE);
    gtk_box_pack_end(GTK_BOX(bar), use_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), bar, FALSE, FALSE, 0);
    g_object_add_weak_pointer(G_OBJECT(use_button), (gpointer *)&use_button);
    check_password();
}

/* ---- what is backed up -------------------------------------------------------------------------------------------- */

static void set_list(const char *key, char **list) {
    g_autoptr(GKeyFile) k = load(config_path);
    g_key_file_set_string_list(k, GROUP, key, (const char *const *)list, g_strv_length(list));
    save_config(k);
    fg_rebuild();
}

static void remove_item(GtkButton *b, gpointer key) {
    const char *item = g_object_get_data(G_OBJECT(b), "item");
    g_autoptr(GKeyFile) k = load(config_path);
    g_auto(GStrv) list = cfg_list(k, key);
    GPtrArray *keep = g_ptr_array_new();
    for (int i = 0; list[i]; i++)
        if (!g_str_equal(list[i], item))
            g_ptr_array_add(keep, list[i]);
    g_ptr_array_add(keep, NULL);
    set_list(key, (char **)keep->pdata);
    g_ptr_array_free(keep, TRUE);
}

static void add_item(GtkButton *b, gpointer key) {
    (void)b;
    gboolean skip = g_str_equal(key, "exclude");
    GtkFileChooserNative *c = gtk_file_chooser_native_new(skip ? "Skip a Folder" : "Back Up a Folder", fg_settings_window,
                                                          GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, skip ? "Skip" : "Add", "Cancel");
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(c), g_get_home_dir());
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(c)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(c));
        g_autoptr(GKeyFile) k = load(config_path);
        g_auto(GStrv) list = cfg_list(k, key);
        if (path && !g_strv_contains((const char *const *)list, path)) {
            guint n = g_strv_length(list);
            list = g_renew(char *, list, n + 2);
            list[n] = g_strdup(path);
            list[n + 1] = NULL;
            set_list(key, list);
        }
    }
    g_object_unref(c);
}

static GtkWidget *remove_button(const char *item, const char *key) {
    GtkWidget *b = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(b, "Remove");
    g_object_set_data_full(G_OBJECT(b), "item", g_strdup(item), g_free);
    g_signal_connect(b, "clicked", G_CALLBACK(remove_item), (gpointer)key);
    return b;
}

static void skipped_page(GtkWidget *body, GKeyFile *k) {
    fg_detail_header("Skipped", back_to_page);
    g_auto(GStrv) list = cfg_list(k, "exclude");
    GtkWidget *card = fg_group(body, "Never backed up");
    for (int i = 0; list[i]; i++) {
        g_autofree char *shown = pretty_path(list[i]);
        gboolean pattern = list[i][0] != '/';
        fg_icon_row(card, fg_tile(pattern ? "text-x-generic-symbolic" : "folder-symbolic", "gray"), shown,
                    pattern ? "Files with names like this" : NULL, remove_button(list[i], "exclude"), FALSE);
    }
    GtkWidget *row = fg_icon_row(card, fg_tile("list-add-symbolic", "blue"), "Skip a Folder…", NULL, NULL, TRUE);
    if (row)
        g_signal_connect(row, "clicked", G_CALLBACK(add_item), "exclude");
    GtkWidget *note = gtk_label_new("Folders that mark themselves as caches (with a CACHEDIR.TAG file) are always skipped.");
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(note), "fg-detail");
    gtk_box_pack_start(GTK_BOX(body), note, FALSE, FALSE, 0);
}

/* ---- options ----------------------------------------------------------------------------------------------------- */

static void schedule_toggled(GtkToggleButton *b, gpointer d) {
    (void)d;
    if (!gtk_toggle_button_get_active(b))
        return;
    g_autoptr(GKeyFile) k = load(config_path);
    g_key_file_set_string(k, GROUP, "schedule", g_object_get_data(G_OBJECT(b), "value"));
    save_config(k);
}

static GtkWidget *schedule_control(const char *current) {
    static const char *const values[] = {"off", "hourly", "daily", "weekly", NULL};
    static const char *const labels[] = {"Off", "Hourly", "Daily", "Weekly", NULL};
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "linked");
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-segmented");
    GSList *group = NULL;
    for (int i = 0; values[i]; i++) {
        GtkWidget *b = gtk_radio_button_new_with_label(group, labels[i]);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), g_str_equal(values[i], current));
        g_object_set_data(G_OBJECT(b), "value", (gpointer)values[i]);
        g_autofree char *name = g_strdup_printf("Back up automatically: %s", labels[i]);
        atk_object_set_name(gtk_widget_get_accessible(b), name);
        g_signal_connect(b, "toggled", G_CALLBACK(schedule_toggled), NULL);
        gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
    }
    return box;
}

static void battery_toggled(GtkSwitch *sw, GParamSpec *p, gpointer d) {
    (void)p, (void)d;
    g_autoptr(GKeyFile) k = load(config_path);
    g_key_file_set_boolean(k, GROUP, "on-battery", gtk_switch_get_active(sw));
    save_config(k);
}

static void compression_saved(GtkComboBox *c, gpointer d) {
    (void)d;
    g_autoptr(GKeyFile) k = load(config_path);
    g_key_file_set_string(k, GROUP, "compression", gtk_combo_box_get_active_id(c));
    save_config(k);
}

/* ---- restore points ------------------------------------------------------------------------------------------- */

static gboolean points_switch_set(GtkSwitch *sw, gboolean on, gpointer d) {
    (void)sw, (void)d;
    helper_set("restore_points", on ? "auto" : "off");
    return TRUE; /* the page is built again from the helper's status */
}

static void keep_changed(GtkComboBox *c, gpointer d) {
    (void)d;
    const char *id = gtk_combo_box_get_active_id(c);
    if (id)
        helper_set("keep", id);
}

static void choose_location(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    GtkFileChooserNative *c = gtk_file_chooser_native_new("Disk for Restore Points", fg_settings_window,
                                                          GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "Choose", "Cancel");
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(c)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(c));
        if (path)
            helper_set("location", path);
    }
    g_object_unref(c);
}

static void restore_points_section(GtkWidget *body) {
    g_autoptr(GHashTable) h = helper_status();
    const char *fs = g_hash_table_lookup(h, "filesystem");
    const char *mode = g_hash_table_lookup(h, "mode");
    const char *setting = g_hash_table_lookup(h, "restore_points");
    const char *location = g_hash_table_lookup(h, "location");
    const char *keep = g_hash_table_lookup(h, "keep");
    const char *count = g_hash_table_lookup(h, "count");
    const char *reason = g_hash_table_lookup(h, "reason");
    gboolean btrfs = g_strcmp0(fs, "btrfs") == 0;
    gboolean on = g_strcmp0(setting, "off") != 0;

    GtkWidget *card = fg_group(body, "System restore points");
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), on && g_strcmp0(mode, "off") != 0);
    gtk_switch_set_state(GTK_SWITCH(sw), on && g_strcmp0(mode, "off") != 0);
    gtk_widget_set_sensitive(sw, !job.running && (btrfs || (location && *location) || !on));
    g_signal_connect(sw, "state-set", G_CALLBACK(points_switch_set), NULL);
    fg_icon_row(card, fg_tile("edit-undo-symbolic", "blue"), "Make a restore point before each update",
                "If an update breaks something, take the system back to how it was. Your own files are not touched.", sw,
                FALSE);
    if (btrfs) {
        fg_icon_row(card, fg_tile("drive-harddisk-symbolic", "gray"), "Btrfs snapshots",
                    "Made in a moment on the system disk; they share everything that did not change.", NULL, FALSE);
    } else {
        g_autofree char *detail =
            location && *location
                ? g_strdup_printf("%s. Copies of the system share the files that did not change.", location)
                : g_strdup_printf("Your system disk is %s, which cannot make snapshots: restore points are copies on "
                                  "another disk formatted for Linux.",
                                  fs ? fs : "unknown");
        fg_icon_row(card, fg_tile("drive-harddisk-symbolic", "gray"), "Disk for restore points", detail,
                    button(location && *location ? "Change…" : "Choose…", G_CALLBACK(choose_location), NULL, FALSE), FALSE);
    }
    GtkWidget *combo = gtk_combo_box_text_new();
    const char *const keeps[] = {"3", "5", "10", "20", NULL};
    for (int i = 0; keeps[i]; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), keeps[i], keeps[i]);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), keep ? keep : "5");
    gtk_widget_set_sensitive(combo, !job.running);
    g_signal_connect(combo, "changed", G_CALLBACK(keep_changed), NULL);
    fg_row(card, "Keep the newest", "Restore points made by hand stay until you remove them.", combo);
    g_autofree char *points_detail =
        job.running && g_strcmp0(job.what, "set") == 0 ? g_strdup(job.text)
        : job.error && g_strcmp0(job.what, "set") == 0 ? g_strdup(job.error)
        : count && g_strcmp0(count, "unknown") != 0
            ? g_strdup_printf(g_str_equal(count, "1") ? "%s restore point" : "%s restore points", count)
        : g_strcmp0(mode, "off") == 0 ? g_strdup("None yet")
                                      : g_strdup("Go back to one, or make one now");
    GtkWidget *row = fg_icon_row(card, fg_tile("document-open-recent-symbolic", "blue"), "Restore Points", points_detail,
                                 fg_chevron(), TRUE);
    if (row)
        g_signal_connect(row, "clicked", G_CALLBACK(open_app), "restore-points");
}

/* ---- the page ------------------------------------------------------------------------------------------------- */

void fg_backup_page(GtkWidget *body) {
    g_autoptr(GKeyFile) k = load(config_path);
    if (!fg_indexing())
        fg_subpages(BACKUP, open_sub);
    if (fg_indexing()) {
        fg_index_sub("disk");
        disk_page(body, k);
        fg_index_sub("skipped");
        skipped_page(body, k);
        fg_index_sub(NULL);
    } else if (g_strcmp0(sub, "disk") == 0) {
        disk_page(body, k);
        return;
    } else if (g_strcmp0(sub, "skipped") == 0) {
        skipped_page(body, k);
        return;
    }
    if (!poll_source && !fg_indexing())
        poll_source = g_timeout_add_seconds(1, poll, NULL);

    g_autoptr(GKeyFile) s = load(state_path);
    gboolean ready = configured(k);
    gboolean running = backup_running(s);
    was_running = running;
    GtkWidget *card = fg_group(body, "Backups");
    if (!ready) {
        GtkWidget *row = fg_icon_row(card, fg_tile("drive-harddisk-symbolic", "blue"), "Choose a backup disk",
                                     "Stillo then backs up your files every hour, encrypted and compressed, and keeps "
                                     "hourly backups for a day, daily ones for a month and weekly ones for a year.",
                                     fg_chevron(), TRUE);
        if (row)
            g_signal_connect_swapped(row, "clicked", G_CALLBACK(open_sub), "disk");
    } else if (running) {
        g_autofree char *t = running_title(s), *d = running_detail(s);
        GtkWidget *trail = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        status_bar = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(status_bar), g_key_file_get_double(s, "status", "fraction", NULL));
        gtk_widget_set_size_request(status_bar, 140, -1);
        gtk_widget_set_valign(status_bar, GTK_ALIGN_CENTER);
        g_object_add_weak_pointer(G_OBJECT(status_bar), (gpointer *)&status_bar);
        gtk_box_pack_start(GTK_BOX(trail), status_bar, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(trail), button("Stop", G_CALLBACK(stop_backup), NULL, FALSE), FALSE, FALSE, 0);
        status_row(card, fg_tile("emblem-synchronizing-symbolic", "active"), t, d, trail);
    } else {
        gint64 last = g_key_file_get_int64(s, "status", "last-success", NULL);
        g_autofree char *error = g_key_file_get_string(s, "status", "last-error", NULL);
        gboolean waiting = g_key_file_get_boolean(s, "status", "waiting-for-disk", NULL);
        g_autofree char *disk = cfg_str(k, "disk-name", "the backup disk");
        g_autofree char *w = when(last);
        g_autofree char *title = last ? g_strdup_printf("Last backup %s", w) : g_strdup("No backup yet");
        GString *detail = g_string_new(NULL);
        if (error)
            g_string_append(detail, error);
        else if (waiting)
            g_string_append_printf(detail, "Waiting for %s: backups continue when it is connected.", disk);
        else {
            int count = g_key_file_get_integer(s, "status", "backups", NULL);
            guint64 free_b = g_key_file_get_uint64(s, "status", "disk-free", NULL);
            g_string_append_printf(detail, "On %s", disk);
            if (count)
                g_string_append_printf(detail, count == 1 ? " · %d backup" : " · %d backups", count);
            if (free_b) {
                g_autofree char *f = g_format_size(free_b);
                g_string_append_printf(detail, " · %s free", f);
            }
        }
        status_row(card, fg_tile(error ? "dialog-warning-symbolic" : "drive-harddisk-symbolic", error ? "orange" : "active"),
                   title, detail->str, button("Back Up Now", G_CALLBACK(back_up_now), NULL, TRUE));
        g_string_free(detail, TRUE);
    }
    if (ready) {
        GtkWidget *row = fg_icon_row(card, fg_tile("document-open-recent-symbolic", "blue"), "Browse Backups",
                                     "See your files as they were, and bring them back", fg_chevron(), TRUE);
        if (row)
            g_signal_connect(row, "clicked", G_CALLBACK(open_app), NULL);

        card = fg_group(body, "Backup disk");
        g_autofree char *disk = cfg_str(k, "disk-name", NULL);
        g_autofree char *repo = cfg_str(k, "repository", "");
        gboolean enc = cfg_bool(k, "encrypt", TRUE);
        g_autofree char *where = pretty_path(repo);
        g_autofree char *detail = g_strdup_printf("%s · %s", where, enc ? "Encrypted" : "Not encrypted");
        row = fg_icon_row(card, fg_tile(enc ? "channel-secure-symbolic" : "drive-removable-media-symbolic", "blue"),
                          disk ? disk : where, detail, fg_chevron(), TRUE);
        if (row)
            g_signal_connect_swapped(row, "clicked", G_CALLBACK(open_sub), "disk");

        card = fg_group(body, "Schedule");
        g_autofree char *schedule = cfg_str(k, "schedule", "hourly");
        fg_row(card, "Back up automatically", "A backup that was missed, such as when the disk was away, runs as soon as it can.",
               schedule_control(schedule));
        GtkWidget *sw = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(sw), cfg_bool(k, "on-battery", TRUE));
        g_signal_connect(sw, "notify::active", G_CALLBACK(battery_toggled), NULL);
        fg_row(card, "Back up on battery power", NULL, sw);
        g_autofree char *comp = cfg_str(k, "compression", "auto");
        GtkWidget *combo = compression_combo(comp);
        g_signal_connect(combo, "changed", G_CALLBACK(compression_saved), NULL);
        fg_row(card, "Compression", "Fast saves space with little work. Smallest saves more, and takes longer.", combo);
        fg_icon_row(card, fg_tile("view-list-symbolic", "gray"), "Backups kept",
                    "Every hourly backup of the last day, one a day for a month, one a week for a year, then one a month. "
                    "Files that did not change are stored once.",
                    NULL, FALSE);

        card = fg_group(body, "Backed up");
        g_auto(GStrv) folders = cfg_list(k, "folders");
        guint nf = g_strv_length(folders);
        for (guint i = 0; i < nf; i++) {
            g_autofree char *shown = pretty_path(folders[i]);
            fg_icon_row(card, fg_tile(g_str_equal(folders[i], g_get_home_dir()) ? "user-home-symbolic" : "folder-symbolic", "blue"),
                        shown, g_str_equal(folders[i], g_get_home_dir()) ? folders[i] : NULL,
                        nf > 1 ? remove_button(folders[i], "folders") : NULL, FALSE);
        }
        row = fg_icon_row(card, fg_tile("list-add-symbolic", "gray"), "Add Folder…", NULL, NULL, TRUE);
        if (row)
            g_signal_connect(row, "clicked", G_CALLBACK(add_item), "folders");
        g_auto(GStrv) skipped = cfg_list(k, "exclude");
        g_autofree char *sk = g_strdup_printf("%u folders and patterns, such as caches and the Trash", g_strv_length(skipped));
        row = fg_icon_row(card, fg_tile("action-unavailable-symbolic", "gray"), "Skipped", sk, fg_chevron(), TRUE);
        if (row)
            g_signal_connect_swapped(row, "clicked", G_CALLBACK(open_sub), "skipped");
    }
    restore_points_section(body);
}
