/* Settings > Drivers: the computer's hardware, the drivers it uses and the ones Stillo recommends.
 *
 * The page talks to /usr/lib/stillo/stillo-drivers from the stillo-drivers package and is shown only when that
 * package is installed. Reading needs no rights and runs in the background (on Manjaro it asks mhwd, which takes a
 * moment); installing goes through pkexec (polkit action org.stillo.drivers.manage). Jobs print
 * "PROGRESS <fraction> <text>" lines and end with "DONE" or "ERROR <message>", as stillo-updates does.
 *
 * For labs: STILLO_DRIVERS_HELPER runs another helper, and STILLO_DRIVERS_DRY_RUN=1 runs jobs with --dry-run and
 * without pkexec, so the page can be clicked through without changing anything. */
#include "settings.h"

#include <string.h>

#define HELPER_PATH STILLO_LIBEXEC "/stillo-drivers"

static const char *helper(void) {
    const char *h = g_getenv("STILLO_DRIVERS_HELPER");
    return h && *h ? h : HELPER_PATH;
}

static gboolean dry_run(void) {
    return g_strcmp0(g_getenv("STILLO_DRIVERS_DRY_RUN"), "1") == 0;
}

gboolean fg_drivers_available(void) {
    return g_file_test(helper(), G_FILE_TEST_IS_EXECUTABLE);
}

/* ---- status ----------------------------------------------------------------------------------------------- */

typedef struct {
    char **f; /* tab-separated fields */
    int n;
} Line;

typedef struct {
    GHashTable *values;
    GPtrArray *devices, *options, *extras, *gaps, *todo; /* of Line* */
} Status;

static void line_free(Line *l) {
    g_strfreev(l->f);
    g_free(l);
}

static Status *status_parse(const char *text) {
    Status *s = g_new0(Status, 1);
    s->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->devices = g_ptr_array_new_with_free_func((GDestroyNotify)line_free);
    s->options = g_ptr_array_new_with_free_func((GDestroyNotify)line_free);
    s->extras = g_ptr_array_new_with_free_func((GDestroyNotify)line_free);
    s->gaps = g_ptr_array_new_with_free_func((GDestroyNotify)line_free);
    s->todo = g_ptr_array_new_with_free_func((GDestroyNotify)line_free);
    g_auto(GStrv) lines = g_strsplit(text ? text : "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *eq = strchr(lines[i], '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *key = lines[i], *value = eq + 1;
        GPtrArray *list = g_str_equal(key, "device")   ? s->devices
                          : g_str_equal(key, "option") ? s->options
                          : g_str_equal(key, "extra")  ? s->extras
                          : g_str_equal(key, "gap")    ? s->gaps
                          : g_str_equal(key, "todo")   ? s->todo
                                                       : NULL;
        if (list) {
            Line *l = g_new0(Line, 1);
            l->f = g_strsplit(value, "\t", -1);
            l->n = g_strv_length(l->f);
            g_ptr_array_add(list, l);
        } else {
            g_hash_table_replace(s->values, g_strdup(key), g_strdup(value));
        }
    }
    return s;
}

static void status_free(Status *s) {
    if (!s)
        return;
    g_hash_table_unref(s->values);
    g_ptr_array_unref(s->devices);
    g_ptr_array_unref(s->options);
    g_ptr_array_unref(s->extras);
    g_ptr_array_unref(s->gaps);
    g_ptr_array_unref(s->todo);
    g_free(s);
}

static const char *get(Status *s, const char *key, const char *fallback) {
    const char *v = s ? g_hash_table_lookup(s->values, key) : NULL;
    return v && *v ? v : fallback;
}

static const char *field(Line *l, int i) {
    return i < l->n ? l->f[i] : "";
}

static gboolean has_flag(Line *l, int i, const char *flag) {
    g_auto(GStrv) flags = g_strsplit(field(l, i), ",", -1);
    return g_strv_contains((const char *const *)flags, flag);
}

/* device = slot kind model vendor ids driver class */
enum { D_SLOT, D_KIND, D_MODEL, D_VENDOR, D_IDS, D_DRIVER, D_CLASS };
/* option = slot id title detail kind flags packages */
enum { O_SLOT, O_ID, O_TITLE, O_DETAIL, O_KIND, O_FLAGS, O_PKGS };
/* extra = id title detail flags packages slot */
enum { X_ID, X_TITLE, X_DETAIL, X_FLAGS, X_PKGS, X_SLOT };
/* gap = kernel packages why */
enum { G_KERNEL, G_PKGS, G_WHY };

static Status *status;          /* the last reading, kept between rebuilds */
static gint64 read_at;          /* when it was read (monotonic µs) */
static gboolean reading;        /* a reading is under way */
static GCancellable *read_cancel;

static void read_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    g_autofree char *text = NULL;
    g_autoptr(GError) error = NULL;
    if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &text, NULL, &error) &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;
    reading = FALSE;
    status_free(status);
    status = status_parse(text);
    read_at = g_get_monotonic_time();
    if (fg_settings_page == DRIVERS || fg_settings_page == SOFTWARE_UPDATE)
        fg_rebuild();
}

static void read_status(void) {
    if (reading || fg_indexing())
        return;
    g_autoptr(GError) error = NULL;
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error,
                                      helper(), "status", NULL);
    if (!p)
        return;
    reading = TRUE;
    if (!read_cancel)
        read_cancel = g_cancellable_new();
    g_subprocess_communicate_utf8_async(p, NULL, read_cancel, read_done, NULL);
    g_object_unref(p);
}

/* ---- jobs through pkexec ---------------------------------------------------------------------------------- */

static struct {
    gboolean running;
    char *title;
    double fraction;
    char *text;
    char *error;
    char *done; /* what the last job did, said once */
} job;

static GtkWidget *progress_bar, *progress_label;

static void show_progress(void) {
    if (progress_bar)
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar), job.fraction);
    if (progress_label)
        gtk_label_set_text(GTK_LABEL(progress_label), job.text ? job.text : "");
}

static void job_finished(const char *error) {
    job.running = FALSE;
    g_clear_pointer(&job.error, g_free);
    job.error = g_strdup(error);
    if (error)
        g_clear_pointer(&job.done, g_free);
    progress_bar = progress_label = NULL;
    read_status();
    fg_rebuild();
}

static void read_line(GObject *source, GAsyncResult *result, gpointer data) {
    GSubprocess *process = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source), result, NULL, NULL);
    if (!line) {
        g_subprocess_wait(process, NULL, NULL);
        int status_code = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
        if (job.running)
            job_finished(status_code == 0 ? NULL
                         : status_code == 126 || status_code == 127
                             ? "Nothing was changed: an administrator's password is needed."
                             : "The driver helper stopped unexpectedly.");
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
    } else if (g_str_has_prefix(line, "RUN ")) {
        g_printerr("stillo-drivers dry run: %s\n", line + 4);
    }
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(source), G_PRIORITY_DEFAULT, NULL, read_line, process);
}

static void run_job(const char *title, const char *done, const char *const *args) {
    if (job.running)
        return;
    GPtrArray *argv = g_ptr_array_new();
    if (!dry_run())
        g_ptr_array_add(argv, "pkexec");
    g_ptr_array_add(argv, (gpointer)helper());
    if (dry_run())
        g_ptr_array_add(argv, "--dry-run");
    for (int i = 0; args[i]; i++)
        g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);
    g_autoptr(GError) error = NULL;
    GSubprocess *process = g_subprocess_newv((const char *const *)argv->pdata,
                                             G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    g_ptr_array_unref(argv);
    if (!process) {
        fg_error(error->message);
        return;
    }
    job.running = TRUE;
    g_clear_pointer(&job.error, g_free);
    g_free(job.done);
    job.done = g_strdup(done);
    g_free(job.title);
    job.title = g_strdup(title);
    job.fraction = 0.02;
    g_free(job.text);
    job.text = g_strdup("Waiting for permission");
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(process));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line, process);
    fg_rebuild();
}

static void free_data(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

/* ---- small parts ------------------------------------------------------------------------------------------ */

static GtkWidget *button(const char *text, gboolean suggested) {
    GtkWidget *b = gtk_button_new_with_label(text);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(b), "fg-pill");
    if (suggested)
        gtk_style_context_add_class(gtk_widget_get_style_context(b), "suggested-action");
    gtk_widget_set_sensitive(b, !job.running);
    return b;
}

static GtkWidget *hint(GtkWidget *body, const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), l, FALSE, FALSE, 0);
    return l;
}

/* A quiet text label in place of a button: "In Use", "Installed". */
static GtkWidget *state_label(const char *text, gboolean check) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    if (check)
        gtk_box_pack_start(GTK_BOX(box), fg_check(TRUE), FALSE, FALSE, 0);
    GtkWidget *l = gtk_label_new(text);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "fg-detail");
    gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 0);
    return box;
}

static const char *kind_icon(const char *kind) {
    static const struct {
        const char *kind, *icon;
    } icons[] = {{"gpu", "video-display-symbolic"},          {"wifi", "network-wireless-symbolic"},
                 {"ethernet", "network-wired-symbolic"},     {"bluetooth", "bluetooth-active-symbolic"},
                 {"audio", "audio-card-symbolic"},           {"camera", "camera-web-symbolic"},
                 {"fingerprint", "auth-fingerprint-symbolic"},    {"storage", "drive-harddisk-symbolic"},
                 {"usb", "media-removable-symbolic"},        {"input", "input-keyboard-symbolic"},
                 {"cpu", "cpu-symbolic"}};
    for (guint i = 0; i < G_N_ELEMENTS(icons); i++)
        if (g_strcmp0(kind, icons[i].kind) == 0)
            return icons[i].icon;
    return "application-x-firmware-symbolic";
}

static const char *kind_title(const char *kind) {
    static const struct {
        const char *kind, *title;
    } titles[] = {{"gpu", "Graphics"},   {"wifi", "Wi-Fi"},        {"ethernet", "Ethernet"}, {"bluetooth", "Bluetooth"},
                  {"audio", "Sound"},    {"camera", "Cameras"},    {"fingerprint", "Fingerprint Readers"},
                  {"storage", "Storage"}, {"usb", "USB"},          {"input", "Keyboards, Mice and Controllers"},
                  {"other", "System Devices"}};
    for (guint i = 0; i < G_N_ELEMENTS(titles); i++)
        if (g_strcmp0(kind, titles[i].kind) == 0)
            return titles[i].title;
    return "Other";
}

static Line *device(const char *slot) {
    for (guint i = 0; status && i < status->devices->len; i++) {
        Line *d = status->devices->pdata[i];
        if (g_str_equal(field(d, D_SLOT), slot))
            return d;
    }
    return NULL;
}

/* The option a device uses now, or the installed one. */
static Line *current_option(const char *slot) {
    Line *installed = NULL;
    for (guint i = 0; status && i < status->options->len; i++) {
        Line *o = status->options->pdata[i];
        if (!g_str_equal(field(o, O_SLOT), slot))
            continue;
        if (has_flag(o, O_FLAGS, "active"))
            return o;
        if (!installed && has_flag(o, O_FLAGS, "installed"))
            installed = o;
    }
    return installed;
}

static gboolean has_options(const char *slot) {
    for (guint i = 0; status && i < status->options->len; i++)
        if (g_str_equal(field(status->options->pdata[i], O_SLOT), slot))
            return TRUE;
    return FALSE;
}

/* ---- actions ---------------------------------------------------------------------------------------------- */

static void install_recommended(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    /* A new graphics driver is asked about once, as switching one by hand is. */
    gboolean graphics = FALSE;
    GString *list = g_string_new(NULL);
    for (guint i = 0; status && i < status->todo->len; i++) {
        Line *t = status->todo->pdata[i];
        graphics |= g_str_equal(field(t, 1), "graphics");
        g_string_append_printf(list, "• %s\n", field(t, 0));
    }
    if (graphics) {
        GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                                GTK_BUTTONS_NONE, "Install the recommended drivers?");
        gtk_message_dialog_format_secondary_text(
            GTK_MESSAGE_DIALOG(ask),
            "%s\nThe new graphics driver is used after a restart. If the screen stays black then, press Ctrl+Alt+F3, "
            "sign in and type  sudo stillo-drivers undo .", list->str);
        gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, "Install", GTK_RESPONSE_ACCEPT, NULL);
        int answer = gtk_dialog_run(GTK_DIALOG(ask));
        gtk_widget_destroy(ask);
        if (answer != GTK_RESPONSE_ACCEPT) {
            g_string_free(list, TRUE);
            return;
        }
    }
    g_string_free(list, TRUE);
    const char *args[] = {"recommended", NULL};
    run_job("Installing recommended drivers", "The recommended drivers are installed.", args);
}

static void add_gaps(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *args[] = {"sync", NULL};
    run_job("Adding drivers for every kernel", "Every kernel has its drivers.", args);
}

static void install_extra(GtkButton *b, gpointer id) {
    (void)b;
    const char *args[] = {"extra", id, NULL};
    run_job("Installing", "Installed.", args);
}

/* Drivers from the AUR are built from scripts anyone can publish: yay shows them and asks in a terminal. */
static void install_aur(GtkButton *b, gpointer pkgs) {
    (void)b;
    g_autofree char *cmd = g_strdup_printf("yay -S --needed %s; echo; echo 'Press Enter to close.'; read _",
                                           (const char *)pkgs);
    const char *argv[] = {"stillo-terminal", "-e", "sh", "-c", cmd, NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        fg_error(error->message);
}

static void restart_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *updates[] = {STILLO_LIBEXEC "/stillo-updates", "restart", NULL};
    const char *reboot[] = {"systemctl", "reboot", NULL};
    gboolean via_updates = g_file_test(updates[0], G_FILE_TEST_IS_EXECUTABLE);
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)(via_updates ? updates : reboot), NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                       &error))
        fg_error(error->message);
}

static gboolean loading;

static void setting_changed(GtkSwitch *sw, GParamSpec *p, gpointer key) {
    (void)p;
    if (loading)
        return;
    const char *args[] = {"set", key, gtk_switch_get_active(sw) ? "yes" : "no", NULL};
    run_job("Saving", NULL, args);
}

/* Changing the graphics driver is asked once: a wrong one can leave the screen black until it is undone. */
static void switch_driver(GtkButton *b, gpointer data) {
    (void)data;
    const char *slot = g_object_get_data(G_OBJECT(b), "slot");
    const char *id = g_object_get_data(G_OBJECT(b), "option");
    const char *title = g_object_get_data(G_OBJECT(b), "title");
    gboolean graphics = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "graphics"));
    Line *now = current_option(slot);
    Line *dev = device(slot);
    GtkWidget *ask = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                            now ? "Switch to %s?" : "Install %s?", title);
    g_autofree char *more = g_strdup_printf(
        "%s%s%s%s",
        now ? "The current driver, " : "",
        now ? field(now, O_TITLE) : "",
        now ? ", is removed first. " : "",
        graphics ? "The new driver is used after a restart. If the screen stays black then, press Ctrl+Alt+F3, sign "
                   "in and type  sudo stillo-drivers undo  to put the current driver back."
                 : "The device can be used once it is installed.");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(ask), "%s", more);
    gtk_dialog_add_buttons(GTK_DIALOG(ask), "Cancel", GTK_RESPONSE_CANCEL, now ? "Switch Driver" : "Install",
                           GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(ask), GTK_RESPONSE_CANCEL);
    int answer = gtk_dialog_run(GTK_DIALOG(ask));
    gtk_widget_destroy(ask);
    if (answer != GTK_RESPONSE_ACCEPT)
        return;
    g_autofree char *what = g_strdup_printf("Installing %s", title);
    g_autofree char *done = g_strdup_printf("%s is installed for %s.", title, dev ? field(dev, D_MODEL) : "the device");
    const char *args[] = {"install", slot, id, NULL};
    run_job(what, done, args);
}

/* The driver in use is kept; only its missing packages are added. No restart, no question. */
static void complete_driver(GtkButton *b, gpointer data) {
    (void)data;
    const char *args[] = {"install", g_object_get_data(G_OBJECT(b), "slot"), g_object_get_data(G_OBJECT(b), "option"),
                          NULL};
    g_autofree char *what = g_strdup_printf("Completing %s", (const char *)g_object_get_data(G_OBJECT(b), "title"));
    run_job(what, "Every part of the driver is installed.", args);
}

/* ---- subpages --------------------------------------------------------------------------------------------- */

static char *sub_shown; /* a device's slot, or "all" */

static void back(void) {
    g_clear_pointer(&sub_shown, g_free);
    fg_rebuild();
}

static void open_sub(const char *sub) {
    g_free(sub_shown);
    sub_shown = g_strdup(sub);
    fg_rebuild();
}

static void show_sub(GtkButton *b, gpointer sub) {
    (void)b;
    open_sub(sub);
}

static void option_rows(GtkWidget *group, const char *slot) {
    for (guint i = 0; i < status->options->len; i++) {
        Line *o = status->options->pdata[i];
        if (!g_str_equal(field(o, O_SLOT), slot))
            continue;
        gboolean active = has_flag(o, O_FLAGS, "active"), installed = has_flag(o, O_FLAGS, "installed");
        gboolean rec = has_flag(o, O_FLAGS, "recommended");
        gboolean free_driver = g_str_equal(field(o, O_KIND), "free");
        g_autofree char *detail = g_strdup_printf("%s%s%s", rec ? "Recommended · " : "",
                                                  free_driver ? "Open source · " : "Proprietary · ", field(o, O_DETAIL));
        GtkWidget *trailing;
        if (active && !installed && !has_flag(o, O_FLAGS, "aur") && !has_flag(o, O_FLAGS, "unavailable")) {
            /* The kernel drives it, but parts such as Vulkan or video decoding are missing. */
            trailing = button("Add Missing Parts", rec);
            g_object_set_data_full(G_OBJECT(trailing), "slot", g_strdup(slot), g_free);
            g_object_set_data_full(G_OBJECT(trailing), "option", g_strdup(field(o, O_ID)), g_free);
            g_object_set_data_full(G_OBJECT(trailing), "title", g_strdup(field(o, O_TITLE)), g_free);
            g_signal_connect(trailing, "clicked", G_CALLBACK(complete_driver), NULL);
        } else if (active)
            trailing = state_label("In Use", TRUE);
        else if (installed && !g_str_has_prefix(field(o, O_ID), "video-") && current_option(slot) == o)
            trailing = state_label("Installed", TRUE);
        else if (has_flag(o, O_FLAGS, "aur")) {
            trailing = button("Install from AUR", FALSE);
            g_signal_connect_data(trailing, "clicked", G_CALLBACK(install_aur), g_strdup(field(o, O_PKGS)),
                                  free_data, 0);
        } else if (has_flag(o, O_FLAGS, "unavailable")) {
            trailing = state_label("Not in the repositories", FALSE);
        } else {
            gboolean any = current_option(slot) != NULL;
            trailing = button(installed ? "Use" : any ? "Switch" : "Install", rec);
            g_object_set_data_full(G_OBJECT(trailing), "slot", g_strdup(slot), g_free);
            g_object_set_data_full(G_OBJECT(trailing), "option", g_strdup(field(o, O_ID)), g_free);
            g_object_set_data_full(G_OBJECT(trailing), "title", g_strdup(field(o, O_TITLE)), g_free);
            Line *dev = device(slot);
            g_object_set_data(G_OBJECT(trailing), "graphics",
                              GINT_TO_POINTER(dev && g_str_equal(field(dev, D_KIND), "gpu")));
            g_signal_connect(trailing, "clicked", G_CALLBACK(switch_driver), NULL);
        }
        fg_icon_row(group, fg_tile(free_driver ? "package-x-generic-symbolic" : "application-x-firmware-symbolic",
                                   active ? "active" : NULL),
                    field(o, O_TITLE), detail, trailing, FALSE);
    }
}

static void job_rows(GtkWidget *body, gboolean always);
static void extra_rows(GtkWidget *body, const char *title, const char *slot);

static void device_page(GtkWidget *body, const char *slot) {
    Line *d = device(slot);
    fg_detail_header(d ? field(d, D_MODEL) : "Device", back);
    job_rows(body, FALSE);
    if (!d) {
        fg_row(fg_group(body, "Device"), "This device is gone", "It was removed or is turned off.", NULL);
        return;
    }
    if (has_options(slot)) {
        option_rows(fg_group(body, "Driver"), slot);
        if (g_str_equal(field(d, D_KIND), "gpu"))
            hint(body, "Proprietary drivers come from the maker and are faster in games and creative apps; open source "
                       "drivers come with Linux. Stillo installs the driver for every installed kernel and adds it "
                       "when you install another kernel.");
    }
    extra_rows(body, "Also Needed", slot);
    GtkWidget *info = fg_group(body, "About");
    fg_row(info, "Maker", field(d, D_VENDOR), NULL);
    fg_row(info, "Model", field(d, D_MODEL), NULL);
    if (*field(d, D_CLASS))
        fg_row(info, "Type", field(d, D_CLASS), NULL);
    fg_row(info, "Kernel driver", *field(d, D_DRIVER) ? field(d, D_DRIVER) : "None", NULL);
    g_autofree char *where = g_strdup_printf("%s · %s", field(d, D_IDS),
                                             g_str_has_prefix(slot, "usb-") ? slot + 4 : slot);
    fg_row(info, "Hardware ID", where, NULL);
    Line *o = current_option(slot);
    if (o && *field(o, O_PKGS))
        fg_row(info, "Packages", field(o, O_PKGS), NULL);
}

static void all_page(GtkWidget *body) {
    fg_detail_header("All Devices", back);
    const char *order[] = {"gpu", "wifi", "ethernet", "bluetooth", "audio", "camera", "fingerprint",
                           "input", "storage", "usb", "other"};
    for (guint k = 0; k < G_N_ELEMENTS(order); k++) {
        GtkWidget *group = NULL;
        for (guint i = 0; i < status->devices->len; i++) {
            Line *d = status->devices->pdata[i];
            if (!g_str_equal(field(d, D_KIND), order[k]))
                continue;
            if (!group)
                group = fg_group(body, kind_title(order[k]));
            const char *drv = field(d, D_DRIVER);
            g_autofree char *detail = g_strdup_printf("%s · %s", field(d, D_VENDOR), *drv ? drv : "no driver");
            GtkWidget *row = fg_icon_row(group, fg_tile(kind_icon(order[k]), *drv ? NULL : "orange"), field(d, D_MODEL),
                                         detail, fg_chevron(), TRUE);
            if (row)
                g_signal_connect_data(row, "clicked", G_CALLBACK(show_sub), g_strdup(field(d, D_SLOT)),
                                      free_data, 0);
        }
    }
}

/* ---- the page --------------------------------------------------------------------------------------------- */

static int count_todo(void) {
    return status ? atoi(get(status, "recommended_missing", "0")) : 0;
}

static void job_progress_row(GtkWidget *group, GtkWidget *tile) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    progress_bar = gtk_progress_bar_new();
    progress_label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(progress_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(progress_label), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), progress_bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), progress_label, FALSE, FALSE, 0);
    gtk_widget_set_size_request(box, 220, -1);
    fg_icon_row(group, tile, job.title ? job.title : "Working", "Keep the computer on. You can close Settings.", box,
                FALSE);
    show_progress();
}

static void job_result_rows(GtkWidget *group) {
    if (job.error)
        fg_icon_row(group, fg_tile("dialog-warning-symbolic", "orange"), "The last change did not finish", job.error,
                    NULL, FALSE);
    else if (job.done && !job.running)
        fg_icon_row(group, fg_tile("emblem-ok-symbolic", "green"), "Done", job.done, NULL, FALSE);
    const char *restart = get(status, "restart", "");
    if (*restart && !job.running) {
        GtkWidget *b = button("Restart Now", TRUE);
        g_signal_connect(b, "clicked", G_CALLBACK(restart_now), NULL);
        fg_icon_row(group, fg_tile("system-reboot-symbolic", "orange"), "Restart to use the new driver", restart, b,
                    FALSE);
    }
}

/* A subpage shows the job and its outcome above its own rows. */
static void job_rows(GtkWidget *body, gboolean always) {
    if (!always && !job.running && !job.error && !job.done && !*get(status, "restart", ""))
        return;
    GtkWidget *group = fg_group(body, NULL);
    if (job.running)
        job_progress_row(group, fg_tile("preferences-system-symbolic", "blue"));
    job_result_rows(group);
}

static void summary_section(GtkWidget *body) {
    GtkWidget *group = fg_group(body, NULL);
    const char *backend = get(status, "backend", "stillo");
    g_autofree char *source = g_strdup_printf(
        "%s · %s", get(status, "distro", "Linux"),
        g_str_equal(backend, "mhwd") ? "detected with Manjaro's hardware database" :
        g_str_equal(backend, "ubuntu") ? "detected with Ubuntu Drivers" :
        g_str_equal(backend, "debian") ? "detected on Debian" : "detected by Stillo");

    GtkWidget *tile = fg_tile("preferences-system-symbolic", "blue");
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-hero-tile");
    if (job.running) {
        job_progress_row(group, tile);
    } else if (!status) {
        GtkWidget *spin = gtk_spinner_new();
        gtk_spinner_start(GTK_SPINNER(spin));
        fg_icon_row(group, tile, "Looking at the hardware", "Finding each device and the drivers that suit it.", spin,
                    FALSE);
    } else {
        int todo = count_todo();
        if (todo) {
            g_autofree char *title = g_strdup_printf(todo == 1 ? "1 recommended change" : "%d recommended changes", todo);
            GtkWidget *go = button("Install Recommended", TRUE);
            g_signal_connect(go, "clicked", G_CALLBACK(install_recommended), NULL);
            GString *what = g_string_new(NULL);
            for (guint i = 0; i < status->todo->len && i < 3; i++)
                g_string_append_printf(what, "%s%s", i ? ", " : "", field(status->todo->pdata[i], 0));
            if (status->todo->len > 3)
                g_string_append_printf(what, " and %u more", status->todo->len - 3);
            g_autofree char *detail = g_strdup_printf("%s.\n%s", what->str, source);
            g_string_free(what, TRUE);
            GtkWidget *row = fg_icon_row(group, tile, title, detail, go, FALSE);
            (void)row;
        } else {
            gtk_style_context_remove_class(gtk_widget_get_style_context(tile), "fg-tint-blue");
            gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-tint-green");
            fg_icon_row(group, tile, "Drivers are up to date", source, NULL, FALSE);
        }
    }
    job_result_rows(group);

    for (guint i = 0; status && i < status->gaps->len; i++) {
        Line *g = status->gaps->pdata[i];
        g_autofree char *title = g_strdup_printf("%s is missing drivers", field(g, G_KERNEL));
        g_autofree char *detail = g_strdup_printf("%s: %s. Without them that kernel may start with a black screen.",
                                                  field(g, G_WHY), field(g, G_PKGS));
        GtkWidget *b = button("Add", i == 0);
        g_signal_connect(b, "clicked", G_CALLBACK(add_gaps), NULL);
        fg_icon_row(group, fg_tile("dialog-warning-symbolic", "red"), title, detail, b, FALSE);
    }
}

static void graphics_section(GtkWidget *body) {
    GtkWidget *group = NULL;
    for (guint i = 0; i < status->devices->len; i++) {
        Line *d = status->devices->pdata[i];
        if (!g_str_equal(field(d, D_KIND), "gpu"))
            continue;
        if (!group)
            group = fg_group(body, "Graphics");
        Line *o = current_option(field(d, D_SLOT));
        const char *drv = field(d, D_DRIVER);
        g_autofree char *detail = o ? g_strdup_printf("%s · Using %s", field(d, D_VENDOR), field(o, O_TITLE))
                                  : g_strdup_printf("%s · %s", field(d, D_VENDOR), *drv ? drv : "No driver");
        gboolean ok = *drv != '\0';
        GtkWidget *row = fg_icon_row(group, fg_tile("video-display-symbolic", ok ? "blue" : "orange"), field(d, D_MODEL),
                                     detail, fg_chevron(), TRUE);
        if (row)
            g_signal_connect_data(row, "clicked", G_CALLBACK(show_sub), g_strdup(field(d, D_SLOT)),
                                  free_data, 0);
    }
}

static void devices_section(GtkWidget *body) {
    GtkWidget *group = fg_group(body, "Hardware");
    const char *kinds[] = {"wifi", "ethernet", "bluetooth", "audio", "camera", "fingerprint"};
    for (guint k = 0; k < G_N_ELEMENTS(kinds); k++) {
        for (guint i = 0; i < status->devices->len; i++) {
            Line *d = status->devices->pdata[i];
            if (!g_str_equal(field(d, D_KIND), kinds[k]))
                continue;
            /* HDMI sound of a graphics card is part of the card. */
            if (g_str_equal(kinds[k], "audio") && strstr(field(d, D_MODEL), "High Definition Audio Controller"))
                continue;
            const char *drv = field(d, D_DRIVER);
            g_autofree char *detail = *drv ? g_strdup_printf("%s · Working", kind_title(kinds[k]))
                                           : g_strdup_printf("%s · No driver", kind_title(kinds[k]));
            GtkWidget *row = fg_icon_row(group, fg_tile(kind_icon(kinds[k]), *drv ? "gray" : "orange"),
                                         field(d, D_MODEL), detail, fg_chevron(), TRUE);
            if (row)
                g_signal_connect_data(row, "clicked", G_CALLBACK(show_sub), g_strdup(field(d, D_SLOT)),
                                      free_data, 0);
        }
    }
    const char *cpu = get(status, "cpu", "");
    if (*cpu)
        fg_icon_row(group, fg_tile(kind_icon("cpu"), "gray"), cpu, "Processor", NULL, FALSE);
    g_autofree char *count = g_strdup_printf("%u devices", status->devices->len);
    GtkWidget *row = fg_icon_row(group, fg_tile("view-list-symbolic", "gray"), "All Devices", count, fg_chevron(), TRUE);
    if (row)
        g_signal_connect(row, "clicked", G_CALLBACK(show_sub), "all");
}

static void extra_rows(GtkWidget *body, const char *title, const char *slot) {
    GtkWidget *group = NULL;
    for (guint i = 0; i < status->extras->len; i++) {
        Line *x = status->extras->pdata[i];
        if (slot && !g_str_equal(field(x, X_SLOT), slot))
            continue;
        if (!group)
            group = fg_group(body, title);
        gboolean installed = has_flag(x, X_FLAGS, "installed");
        GtkWidget *trailing;
        if (installed)
            trailing = state_label("Installed", TRUE);
        else if (has_flag(x, X_FLAGS, "aur")) {
            trailing = button("Install from AUR", FALSE);
            g_signal_connect_data(trailing, "clicked", G_CALLBACK(install_aur), g_strdup(field(x, X_PKGS)),
                                  free_data, 0);
        } else if (has_flag(x, X_FLAGS, "unavailable"))
            trailing = state_label("Not in the repositories", FALSE);
        else {
            trailing = button("Install", FALSE);
            g_signal_connect_data(trailing, "clicked", G_CALLBACK(install_extra), g_strdup(field(x, X_ID)),
                                  free_data, 0);
        }
        const char *id = field(x, X_ID);
        const char *icon = g_str_has_suffix(id, "ucode")       ? "cpu-symbolic"
                           : g_str_equal(id, "bluetooth")      ? "bluetooth-active-symbolic"
                           : g_str_equal(id, "fingerprint")    ? "auth-fingerprint-symbolic"
                           : g_str_has_suffix(id, "-guest")    ? "computer-symbolic"
                           : g_str_equal(id, "switcheroo")     ? "video-display-symbolic"
                           : g_str_equal(id, "sof-firmware")   ? "audio-card-symbolic"
                                                               : "application-x-firmware-symbolic";
        fg_icon_row(group, fg_tile(icon, installed ? "gray" : "blue"), field(x, X_TITLE), field(x, X_DETAIL), trailing,
                    FALSE);
    }
}

static void extras_section(GtkWidget *body) {
    extra_rows(body, "Firmware and Extras", NULL);
}

static void automatic_section(GtkWidget *body) {
    GtkWidget *group = fg_group(body, "Automatic");
    GtkWidget *sync = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sync), g_strcmp0(get(status, "auto_sync", "yes"), "yes") == 0);
    gtk_widget_set_sensitive(sync, !job.running && status);
    g_signal_connect(sync, "notify::active", G_CALLBACK(setting_changed), "auto_sync");
    fg_row(group, "Keep drivers in step with kernels",
           "When a kernel is installed, its graphics, Wi-Fi and other driver modules are installed with it.", sync);
    GtkWidget *notify = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(notify), g_strcmp0(get(status, "notify", "yes"), "yes") == 0);
    gtk_widget_set_sensitive(notify, !job.running && status);
    g_signal_connect(notify, "notify::active", G_CALLBACK(setting_changed), "notify");
    fg_row(group, "Tell me about recommended drivers",
           "A notification when new hardware or a new kernel needs a driver. Drivers are never switched on their own.",
           notify);
    hint(body, "Driver updates arrive with the rest of the system's updates. Stillo checks the hardware at every start, "
               "so a new graphics card or Wi-Fi card gets its driver suggested right away.");
}

void fg_drivers_page(GtkWidget *body) {
    loading = TRUE;
    progress_bar = progress_label = NULL;
    if (fg_indexing()) {
        fg_subpages(DRIVERS, open_sub);
        fg_row(fg_group(body, "Drivers"), "Install recommended drivers",
               "Graphics card NVIDIA AMD Intel proprietary open source Nouveau firmware microcode Wi-Fi Broadcom", NULL);
        loading = FALSE;
        return;
    }
    /* Read again when the page is shown after a while: a terminal or the pacman hook may have changed things. */
    if (!status || (!job.running && g_get_monotonic_time() - read_at > 15 * G_USEC_PER_SEC))
        read_status();
    if (sub_shown && status && g_str_equal(sub_shown, "all")) {
        all_page(body);
    } else if (sub_shown && status) {
        device_page(body, sub_shown);
    } else {
        summary_section(body);
        if (status) {
            graphics_section(body);
            devices_section(body);
            extras_section(body);
            automatic_section(body);
        }
    }
    loading = FALSE;
}

/* For Software Update: "Drivers: up to date" or the count, read in the background like the page. */
int fg_drivers_pending(void) {
    if (!status && fg_drivers_available())
        read_status();
    return status ? count_todo() : -1;
}
