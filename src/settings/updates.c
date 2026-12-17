/* Settings > Software Update: updates, automatic updates, the kernel and restarts on Stillo Linux.
 *
 * The page talks to /usr/lib/stillo/stillo-updates from the stillo-updates package. Reading the status needs no rights; installing and changing settings go through
 * pkexec (polkit action org.stillo.updates.manage). Long jobs print "PROGRESS <fraction> <text>" lines and
 * end with "DONE" or "ERROR <message>"; the page keeps their state across rebuilds. */
#include "settings.h"

#include <string.h>

#define HELPER STILLO_LIBEXEC "/stillo-updates"

gboolean fg_updates_available(void) {
    return g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE);
}

/* ---- status ----------------------------------------------------------------------------------------------- */

typedef struct {
    GHashTable *values;           /* key -> last value */
    GPtrArray *updates, *security, *news, *pacnew;
} Status;

static Status *status_read(void) {
    Status *s = g_new0(Status, 1);
    s->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->updates = g_ptr_array_new_with_free_func(g_free);
    s->security = g_ptr_array_new_with_free_func(g_free);
    s->news = g_ptr_array_new_with_free_func(g_free);
    s->pacnew = g_ptr_array_new_with_free_func(g_free);
    const char *argv[] = {HELPER, "status", NULL};
    g_autofree char *out = NULL;
    int status = 0;
    if (!fg_indexing() && (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                                        &out, NULL, &status, NULL) || status != 0))
        g_hash_table_insert(s->values, g_strdup("unavailable"), g_strdup("yes"));
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *eq = strchr(lines[i], '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *key = lines[i], *value = eq + 1;
        if (g_str_equal(key, "update"))
            g_ptr_array_add(s->updates, g_strdup(value));
        else if (g_str_equal(key, "security_fix"))
            g_ptr_array_add(s->security, g_strdup(value));
        else if (g_str_equal(key, "news"))
            g_ptr_array_add(s->news, g_strdup(value));
        else if (g_str_equal(key, "pacnew_file"))
            g_ptr_array_add(s->pacnew, g_strdup(value));
        else
            g_hash_table_replace(s->values, g_strdup(key), g_strdup(value));
    }
    return s;
}

static void status_free(Status *s) {
    g_hash_table_unref(s->values);
    g_ptr_array_unref(s->updates);
    g_ptr_array_unref(s->security);
    g_ptr_array_unref(s->news);
    g_ptr_array_unref(s->pacnew);
    g_free(s);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC(Status, status_free)

static const char *get(Status *s, const char *key, const char *fallback) {
    const char *v = g_hash_table_lookup(s->values, key);
    return v && *v ? v : fallback;
}

static gint64 get_time(Status *s, const char *key) {
    return g_ascii_strtoll(get(s, key, "0"), NULL, 10);
}

/* "today at 14:05", "yesterday", "3 days ago" */
static char *when(gint64 epoch) {
    if (epoch <= 0)
        return g_strdup("never");
    g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(epoch);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    int days = g_date_time_get_day_of_year(now) - g_date_time_get_day_of_year(then) +
               365 * (g_date_time_get_year(now) - g_date_time_get_year(then));
    if (days <= 0)
        return g_date_time_format(then, "today at %H:%M");
    if (days == 1)
        return g_date_time_format(then, "yesterday at %H:%M");
    return g_strdup_printf("%d days ago", days);
}

/* ---- jobs through pkexec ------------------------------------------------------------------------------------ */

static struct {
    gboolean running;
    char *what;   /* "upgrade", "kernel", "check", ... */
    double fraction;
    char *text;
    char *error;  /* the last job's error, shown until the next job */
    gboolean done; /* the last job finished well: say so once */
} job;

static GtkWidget *progress_bar, *progress_label;

static void show_progress(void) {
    if (progress_bar)
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar), job.fraction);
    if (progress_label)
        gtk_label_set_text(GTK_LABEL(progress_label), job.text ? job.text : "");
}

static void read_line(GObject *source, GAsyncResult *result, gpointer data);

static void job_finished(const char *error) {
    job.running = FALSE;
    g_clear_pointer(&job.error, g_free);
    job.error = g_strdup(error);
    job.done = error == NULL;
    progress_bar = progress_label = NULL;
    fg_rebuild();
}

static void read_line(GObject *source, GAsyncResult *result, gpointer data) {
    GSubprocess *process = data;
    g_autoptr(GError) error = NULL;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source), result, NULL, &error);
    if (!line) {
        /* The helper ended. pkexec says 126 (dismissed) or 127 (not allowed) when no password was given. */
        g_subprocess_wait(process, NULL, NULL);
        int status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
        if (job.running)
            job_finished(status == 0 ? NULL
                         : status == 126 || status == 127 ? "Nothing was changed: an administrator's password is needed."
                                                          : "The update helper stopped unexpectedly.");
        g_object_unref(process);
        g_object_unref(source);
        return;
    }
    if (g_str_has_prefix(line, "PROGRESS ")) {
        char *rest = NULL;
        job.fraction = CLAMP(g_ascii_strtod(line + 9, &rest), 0, 1);
        g_free(job.text);
        job.text = g_strdup(rest && *rest ? rest + 1 : "");
        show_progress();
    } else if (g_str_equal(line, "DONE")) {
        job_finished(NULL);
    } else if (g_str_has_prefix(line, "ERROR ")) {
        job_finished(line + 6);
    }
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(source), G_PRIORITY_DEFAULT, NULL, read_line, process);
}

static void run_job(const char *what, const char *const *args) {
    if (job.running)
        return;
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, "pkexec");
    g_ptr_array_add(argv, HELPER);
    for (int i = 0; args[i]; i++)
        g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);
    g_autoptr(GError) error = NULL;
    GSubprocess *process =
        g_subprocess_newv((const char *const *)argv->pdata, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                          &error);
    g_ptr_array_unref(argv);
    if (!process) {
        fg_error(error->message);
        return;
    }
    job.running = TRUE;
    job.done = FALSE;
    g_clear_pointer(&job.error, g_free);
    g_free(job.what);
    job.what = g_strdup(what);
    job.fraction = 0.02;
    g_free(job.text);
    job.text = g_strdup("Waiting for permission");
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(process));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line, process);
    fg_rebuild();
}

static void set_value(const char *key, const char *value) {
    const char *args[] = {"set", key, value, NULL};
    run_job("set", args);
}

/* ---- actions ----------------------------------------------------------------------------------------------- */

static void update_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *args[] = {"upgrade", NULL};
    run_job("upgrade", args);
}

static void check_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *args[] = {"check", NULL};
    run_job("check", args);
}

static void news_read(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *args[] = {"news-ack", NULL};
    run_job("news-ack", args);
}

static void restart_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {HELPER, "restart", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, &error))
        fg_error(error->message);
}

static void open_link(GtkButton *b, gpointer uri) {
    (void)b;
    gtk_show_uri_on_window(fg_settings_window, uri, GDK_CURRENT_TIME, NULL);
}

/* AUR packages are built from scripts anyone can publish, so they are updated in a terminal where yay shows
 * what changed and asks for the password itself, never in the background. */
static void update_aur(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {"stillo-terminal", "-e", "sh", "-c",
                          "yay -Sua; echo; echo 'Press Enter to close.'; read _", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        fg_error(error->message);
}

static gboolean loading;

static void mode_changed(GtkComboBox *combo, gpointer d) {
    (void)d;
    if (loading)
        return;
    set_value("mode", gtk_combo_box_get_active_id(combo));
}

static void bool_changed(GtkSwitch *sw, GParamSpec *p, gpointer key) {
    (void)p;
    if (loading)
        return;
    set_value(key, gtk_switch_get_active(sw) ? "yes" : "no");
}

static char *kernel_before;

static void kernel_changed(GtkComboBox *combo, gpointer d) {
    (void)d;
    if (loading)
        return;
    const char *want = gtk_combo_box_get_active_id(combo);
    const char *what = g_str_equal(want, "lts")        ? "Install the long-term support kernel and remove the latest kernel?"
                       : g_str_equal(want, "mainline") ? "Install the latest kernel and remove the long-term support kernel?"
                                                       : "Install both kernels?";
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                            "%s", what);
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(ask),
        "This also brings the system up to date. With the NVIDIA driver, the driver for the new kernel is installed "
        "first. The change takes effect after a restart.");
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Change Kernel", GTK_RESPONSE_ACCEPT, NULL);
    int answer = gtk_dialog_run(GTK_DIALOG(ask));
    gtk_widget_destroy(ask);
    if (answer != GTK_RESPONSE_ACCEPT) {
        loading = TRUE;
        gtk_combo_box_set_active_id(combo, kernel_before);
        loading = FALSE;
        return;
    }
    const char *args[] = {"kernel", want, NULL};
    run_job("kernel", args);
}

/* ---- subpages ---------------------------------------------------------------------------------------------- */

static const char *sub_shown;

static void back(void) {
    sub_shown = NULL;
    fg_rebuild();
}

static void open_sub(const char *sub) {
    sub_shown = sub;
    fg_rebuild();
}

static void show_list(GtkButton *b, gpointer sub) {
    (void)b;
    open_sub(sub);
}

static gboolean is_security(Status *s, const char *name) {
    for (guint i = 0; i < s->security->len; i++)
        if (g_str_equal(s->security->pdata[i], name))
            return TRUE;
    return FALSE;
}

static void updates_list(GtkWidget *body, Status *s) {
    fg_detail_header("Available Updates", back);
    if (!s->updates->len) {
        fg_row(fg_group(body, "Updates"), "Nothing to install", "Stillo is up to date.", NULL);
        return;
    }
    GtkWidget *group = fg_group(body, "Updates");
    for (guint i = 0; i < s->updates->len; i++) {
        /* checkupdates: "name old -> new" */
        g_auto(GStrv) f = g_strsplit(s->updates->pdata[i], " ", -1);
        if (g_strv_length(f) < 4)
            continue;
        g_autofree char *detail = g_strdup_printf("%s → %s%s", f[1], f[3], is_security(s, f[0]) ? " · security fix" : "");
        fg_row(group, f[0], detail, NULL);
    }
}

static void pacnew_list(GtkWidget *body, Status *s) {
    fg_detail_header("New Configuration Files", back);
    GtkWidget *group = fg_group(body, "Files");
    for (guint i = 0; i < s->pacnew->len; i++)
        fg_row(group, s->pacnew->pdata[i], "The package's new version is beside the one in use.", NULL);
    gtk_box_pack_start(GTK_BOX(body),
                       gtk_label_new("Compare and merge them in a terminal with  sudo DIFFPROG=meld pacdiff  "
                                     "(or plain  sudo pacdiff )."),
                       FALSE, FALSE, 0);
}

/* ---- the page ---------------------------------------------------------------------------------------------- */

static GtkWidget *button(const char *text, GCallback cb, gpointer data, gboolean suggested) {
    GtkWidget *b = gtk_button_new_with_label(text);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    if (suggested)
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "suggested-action");
    gtk_widget_set_sensitive(b, !job.running);
    g_signal_connect(b, "clicked", cb, data);
    return b;
}

static GtkWidget *combo(const char *const *ids, const char *const *labels, int n, const char *active, GCallback cb) {
    GtkWidget *c = gtk_combo_box_text_new();
    for (int i = 0; i < n; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c), ids[i], labels[i]);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(c), active);
    gtk_widget_set_valign(c, GTK_ALIGN_CENTER);
    gtk_widget_set_sensitive(c, !job.running);
    g_signal_connect(c, "changed", cb, NULL);
    return c;
}

static GtkWidget *hint(GtkWidget *body, const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), l, FALSE, FALSE, 0);
    return l;
}

static void open_drivers(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    fg_show_page(DRIVERS);
}

static void status_section(GtkWidget *body, Status *s) {
    GtkWidget *group = fg_group(body, "Updates");
    int pending = s->updates->len, security = s->security->len;
    gboolean apt = g_str_equal(get(s, "backend", ""), "apt");

    if (job.running) {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        progress_bar = gtk_progress_bar_new();
        progress_label = gtk_label_new(NULL);
        gtk_label_set_xalign(GTK_LABEL(progress_label), 0);
        gtk_label_set_ellipsize(GTK_LABEL(progress_label), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(box), progress_bar, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), progress_label, FALSE, FALSE, 0);
        gtk_widget_set_size_request(box, 220, -1);
        const char *title = g_strcmp0(job.what, "upgrade") == 0  ? "Installing updates"
                            : g_strcmp0(job.what, "kernel") == 0 ? "Changing the kernel"
                            : g_strcmp0(job.what, "check") == 0  ? "Checking for updates"
                                                                 : "Saving";
        fg_icon_row(group, fg_tile("software-update-available-symbolic", "active"), title,
                    "Keep the computer on. You can close Settings.", box, FALSE);
        show_progress();
    } else if (pending) {
        g_autofree char *title = g_strdup_printf(pending == 1 ? "%d update available" : "%d updates available", pending);
        g_autofree char *detail =
            apt ? g_strdup_printf("%d with security fixes.", security) :
            security ? g_strdup_printf("%d with security fixes. Everything is installed together, as Arch requires.",
                                       security)
                     : g_strdup("Installed together, as Arch requires.");
        fg_icon_row(group, fg_tile("software-update-available-symbolic", security ? "red" : "blue"), title, detail,
                    button("Update Now", G_CALLBACK(update_now), NULL, TRUE), FALSE);
        GtkWidget *row = fg_icon_row(group, fg_tile("view-list-symbolic", "gray"), "Show Updates",
                                     "Each package with its new version", fg_chevron(), TRUE);
        if (row)
            g_signal_connect(row, "clicked", G_CALLBACK(show_list), "updates");
    } else {
        g_autofree char *checked = when(get_time(s, "last_check"));
        g_autofree char *detail = g_strdup_printf("Last checked %s.", checked);
        fg_icon_row(group, fg_tile("emblem-ok-symbolic", "green"), get_time(s, "last_check") ? "Stillo is up to date" : "Check for updates", detail,
                    button("Check Now", G_CALLBACK(check_now), NULL, FALSE), FALSE);
    }
    if (pending && !job.running) {
        g_autofree char *checked = when(get_time(s, "last_check"));
        g_autofree char *detail = g_strdup_printf("Last checked %s.", checked);
        fg_row(group, "Check again", detail, button("Check Now", G_CALLBACK(check_now), NULL, FALSE));
    }
    if (g_strcmp0(get(s, "aur_helper", ""), "yay") == 0)
        fg_icon_row(group, fg_tile("package-x-generic-symbolic", "orange"), "AUR packages",
                    "Built from community scripts: yay shows what changed and asks before installing.",
                    button("Update in Terminal", G_CALLBACK(update_aur), NULL, FALSE), FALSE);
    if (g_strcmp0(get(s, "flatpak", "no"), "yes") == 0)
        hint(body, "Update Now also updates Flatpak apps.");

    if (fg_drivers_available() && !fg_indexing()) {
        /* Driver updates come with the system's; Drivers adds what new hardware or a new kernel still lacks. */
        int n = fg_drivers_pending();
        g_autofree char *detail = n < 0   ? g_strdup("Checking the hardware")
                                  : n == 0 ? g_strdup("Every device has its driver.")
                                           : g_strdup_printf(n == 1 ? "1 recommended change" : "%d recommended changes", n);
        GtkWidget *row = fg_icon_row(group, fg_tile("application-x-firmware-symbolic", n > 0 ? "orange" : "teal"),
                                     "Drivers", detail, fg_chevron(), TRUE);
        if (row)
            g_signal_connect(row, "clicked", G_CALLBACK(open_drivers), NULL);
    }
    if (job.error) {
        fg_icon_row(group, fg_tile("dialog-warning-symbolic", "orange"), "The last change did not finish", job.error, NULL,
                    FALSE);
    }
    if (g_strcmp0(get(s, "last_result", ""), "failed") == 0 && !job.running && !job.error) {
        g_autofree char *at = when(get_time(s, "last_install"));
        g_autofree char *detail = g_strdup_printf("The update %s stopped; nothing was restarted. "
                                                  "Details are in /var/log/stillo-updates.log.", at);
        fg_icon_row(group, fg_tile("dialog-warning-symbolic", "orange"), "Updates could not be installed", detail, NULL,
                    FALSE);
    }
}

static void restart_section(GtkWidget *body, Status *s) {
    const char *need = get(s, "restart_need", "");
    if (!*need)
        return;
    const char *method = get(s, "restart_method", "reboot");
    GtkWidget *group = fg_group(body, "Restart");
    g_autofree char *detail = g_strdup_printf("%s %s", get(s, "restart_detail", ""),
                                              g_str_equal(method, "kexec")         ? "A fast restart skips the firmware and the boot menu."
                                              : g_str_equal(method, "soft-reboot") ? "Only the system services restart, not the computer."
                                                                                   : "");
    fg_icon_row(group, fg_tile("system-reboot-symbolic", "orange"), "Restart to finish updating", g_strstrip(detail),
                button(g_str_equal(method, "reboot") ? "Restart Now" : "Fast Restart", G_CALLBACK(restart_now), NULL, TRUE),
                FALSE);
}

static void attention_section(GtkWidget *body, Status *s) {
    const char *paused = get(s, "paused", "");
    if (s->news->len) {
        GtkWidget *group = fg_group(body, "Arch Linux News");
        for (guint i = 0; i < s->news->len; i++) {
            g_auto(GStrv) f = g_strsplit(s->news->pdata[i], "\t", 3);
            if (g_strv_length(f) < 3)
                continue;
            g_autofree char *date = when(g_ascii_strtoll(f[0], NULL, 10));
            GtkWidget *read = gtk_button_new_with_label("Read");
            gtk_widget_set_valign(read, GTK_ALIGN_CENTER);
            g_signal_connect_data(read, "clicked", G_CALLBACK(open_link), g_strdup(f[2]), (GClosureNotify)g_free, 0);
            fg_icon_row(group, fg_tile("dialog-information-symbolic", "orange"), f[1], date, read, FALSE);
        }
        fg_row(group, "Done reading",
               "Automatic updates wait until news that may need a manual step is marked as read.",
               button("Mark as Read", G_CALLBACK(news_read), NULL, FALSE));
    } else if (*paused) {
        GtkWidget *group = fg_group(body, "Automatic Updates Paused");
        fg_icon_row(group, fg_tile("media-playback-pause-symbolic", "orange"), "Waiting", paused, NULL, FALSE);
    }
    if (s->pacnew->len) {
        GtkWidget *group = fg_group(body, "Configuration Files");
        g_autofree char *title = g_strdup_printf(s->pacnew->len == 1 ? "%u file has a new version"
                                                                     : "%u files have new versions",
                                                 s->pacnew->len);
        GtkWidget *row = fg_icon_row(group, fg_tile("document-properties-symbolic", "gray"), title,
                                     "Updates keep your changes and put the new version beside them.", fg_chevron(), TRUE);
        if (row)
            g_signal_connect(row, "clicked", G_CALLBACK(show_list), "pacnew");
    }
}

static void add_kernel(GtkButton *button_widget, gpointer data) {
    (void)button_widget;
    const char *args[] = {"kernel", data, NULL};
    run_job("kernel", args);
}

static void settings_section(GtkWidget *body, Status *s) {
    GtkWidget *group = fg_group(body, "Automatic Updates");
    gboolean apt = g_str_equal(get(s, "backend", ""), "apt");
    if (apt) {
        const char *ids[] = {"system", "off", "security", "all"};
        const char *labels[] = {"System default", "Off", "Security updates", "All updates"};
        fg_row(group, "Install automatically", "Use the system’s unattended upgrades schedule. System default restores the existing policy.",
               combo(ids, labels, 4, get(s, "mode", "system"), G_CALLBACK(mode_changed)));
    } else {
        const char *mode_ids[] = {"off", "security", "all"};
        const char *mode_labels[] = {"Off", "Security updates", "All updates"};
        fg_row(group, "Install automatically",
               "Security updates installs everything on days an update fixes a security problem or brings a new kernel.",
               combo(mode_ids, mode_labels, 3, get(s, "mode", "off"), G_CALLBACK(mode_changed)));
    }
    GtkWidget *notify = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(notify), g_strcmp0(get(s, "notify", "yes"), "yes") == 0);
    gtk_widget_set_valign(notify, GTK_ALIGN_CENTER);
    gtk_widget_set_sensitive(notify, !job.running);
    g_signal_connect(notify, "notify::active", G_CALLBACK(bool_changed), "notify");
    fg_row(group, "Tell me when updates are available", "A notification that opens this page.", notify);
    if (apt) {
        GtkWidget *kg = fg_group(body, "Kernel");
        fg_row(kg, "Running kernel", get(s, "running_kernel", ""), NULL);
        if (get(s, "kernel_generic", NULL))
            fg_row(kg, "Standard kernel", get(s, "kernel_generic", ""), button("Install", G_CALLBACK(add_kernel), "generic", FALSE));
        if (get(s, "kernel_hwe", NULL))
            fg_row(kg, "Hardware enablement kernel", get(s, "kernel_hwe", ""), button("Install", G_CALLBACK(add_kernel), "hwe", FALSE));
        hint(body, "Check for updates to refresh available kernels. Adding a kernel keeps your previous kernel available at startup.");
        return;
    }
    hint(body, "Before installing on its own, Stillo checks the Arch Linux news and waits while an item that may need "
               "a manual step is unread. It also waits on battery, on a metered connection or with less than 2 GB free, "
               "updates the package keys first and never installs single packages. A Btrfs system gets a snapshot "
               "before each update. It checks every six hours.");

    if (!g_str_equal(get(s, "distribution", "stillo"), "stillo"))
        return;
    GtkWidget *kgroup = fg_group(body, "Kernel");
    const char *kernel_ids[] = {"lts", "mainline", "both"};
    const char *kernel_labels[] = {"Long-term support", "Latest", "Both"};
    g_free(kernel_before);
    kernel_before = g_strdup(get(s, "kernel", "lts"));
    g_autofree char *kdetail = g_strdup_printf(
        "Running %s. Long-term support changes less and gets fixes for years; Latest supports the newest hardware.%s",
        get(s, "running_kernel", "?"),
        g_strcmp0(get(s, "nvidia", "no"), "yes") == 0 ? " The NVIDIA driver follows the kernel." : "");
    fg_row(kgroup, "Kernel", kdetail, combo(kernel_ids, kernel_labels, 3, kernel_before, G_CALLBACK(kernel_changed)));
    GtkWidget *fast = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(fast), g_strcmp0(get(s, "fast_restart", "yes"), "yes") == 0);
    gtk_widget_set_valign(fast, GTK_ALIGN_CENTER);
    gtk_widget_set_sensitive(fast, !job.running);
    g_signal_connect(fast, "notify::active", G_CALLBACK(bool_changed), "fast_restart");
    fg_row(kgroup, "Fast restart after a kernel update",
           "Starts the new kernel directly (kexec), without the firmware and boot menu. Not used with the NVIDIA "
           "driver, which needs a full restart.",
           fast);
    hint(body, "The Linux kernel cannot be replaced while it runs, so a kernel update waits for a restart that suits "
               "you. Until then the running kernel keeps its drivers, so USB drives and other devices keep working.");
}

void fg_updates_page(GtkWidget *body) {
    loading = TRUE;
    progress_bar = progress_label = NULL;
    g_autoptr(Status) s = status_read();
    if (fg_indexing())
        fg_subpages(SOFTWARE_UPDATE, open_sub);
    if (get(s, "unavailable", NULL)) {
        fg_row(fg_group(body, "Updates"), "Cannot read system updates", "Check the system package manager and Stillo update helper.", NULL);
        loading = FALSE;
        return;
    }
    if (sub_shown && g_str_equal(sub_shown, "updates")) {
        updates_list(body, s);
    } else if (sub_shown && g_str_equal(sub_shown, "pacnew")) {
        pacnew_list(body, s);
    } else {
        restart_section(body, s);
        status_section(body, s);
        attention_section(body, s);
        settings_section(body, s);
    }
    loading = FALSE;
}
