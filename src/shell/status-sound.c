/* Sound in the status panel: output and input volume sliders, each with a menu to pick the device, and the
 * output menu's per-app volumes. It reads and writes PulseAudio (PipeWire's pulse server) through pactl, as
 * Settings > Sound does, and follows `pactl subscribe` so the bar's speaker icon stays current. */
#include "status.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>

typedef struct {
    char *name, *description;
} Device;

typedef struct {
    char *index, *app, *icon;
    int volume;
    gboolean muted;
} Stream;

/* A Bluetooth headset's card: its profiles decide between high quality playback and headset mode. */
typedef struct {
    char *name, *description, *active, *music, *headset, *path;
} Card;

typedef struct {
    char *sink, *source;
    int sink_volume, source_volume;
    gboolean sink_muted, source_muted, have;
    GPtrArray *sinks, *sources, *streams, *cards;
} Snapshot;

static Snapshot *now;
static gboolean collecting, dirty;
static guint refresh_source;
static gint64 user_until; /* the sliders ignore readings while the user moves them */

/* Widgets of the open panel. */
static GtkWidget *out_scale, *in_scale, *out_mute, *in_mute, *in_row, *column;
static Expander *out_menu, *in_menu;

static void device_free(gpointer data) {
    Device *d = data;
    g_free(d->name); g_free(d->description); g_free(d);
}

static void card_free(gpointer data) {
    Card *c = data;
    g_free(c->name); g_free(c->description); g_free(c->active); g_free(c->music); g_free(c->headset); g_free(c->path); g_free(c);
}

static void stream_free(gpointer data) {
    Stream *s = data;
    g_free(s->index); g_free(s->app); g_free(s->icon); g_free(s);
}

static void snapshot_free(gpointer data) {
    Snapshot *s = data;
    if (!s) return;
    g_free(s->sink); g_free(s->source);
    g_ptr_array_unref(s->sinks); g_ptr_array_unref(s->sources); g_ptr_array_unref(s->streams);
    if (s->cards) g_ptr_array_unref(s->cards);
    g_free(s);
}

/* ---- Reading, off the main thread ---- */

static char *pactl(const char *a, const char *b) {
    char *args[] = {"pactl", (char *)a, (char *)b, NULL};
    char **env = g_environ_setenv(g_get_environ(), "LC_ALL", "C", TRUE);
    char *out = NULL;
    int status = 0;
    gboolean ok = g_spawn_sync(NULL, args, env, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out,
                               NULL, &status, NULL);
    g_strfreev(env);
    if (!ok || !g_spawn_check_wait_status(status, NULL)) {
        g_free(out);
        return NULL;
    }
    return g_strstrip(out);
}

static int first_percent(const char *text) {
    const char *pct = text ? strchr(text, '%') : NULL;
    if (!pct) return 0;
    while (pct > text && g_ascii_isdigit(pct[-1])) --pct;
    return atoi(pct);
}

static GPtrArray *devices(const char *kind) {
    GPtrArray *all = g_ptr_array_new_with_free_func(device_free);
    g_autofree char *out = pactl("list", kind);
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    Device *current = NULL;
    for (char **it = lines; *it; ++it) {
        char *line = g_strstrip(*it);
        if (g_str_has_prefix(line, "Name: ")) {
            current = NULL;
            if (g_str_has_suffix(line, ".monitor")) continue;
            current = g_new0(Device, 1);
            current->name = g_strdup(line + 6);
            g_ptr_array_add(all, current);
        } else if (current && !current->description && g_str_has_prefix(line, "Description: ")) {
            current->description = g_strdup(line + 13);
        }
    }
    return all;
}

static char *property(const char *line, const char *key) {
    if (!g_str_has_prefix(line, key) || !g_str_has_prefix(line + strlen(key), " = \"")) return NULL;
    const char *start = line + strlen(key) + 4;
    const char *end = strrchr(start, '"');
    return end ? g_strndup(start, end - start) : NULL;
}

static GPtrArray *streams(void) {
    GPtrArray *all = g_ptr_array_new_with_free_func(stream_free);
    g_autofree char *out = pactl("list", "sink-inputs");
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    Stream *current = NULL;
    for (char **it = lines; *it; ++it) {
        char *line = g_strstrip(*it), *value = NULL;
        if (g_str_has_prefix(line, "Sink Input #")) {
            current = g_new0(Stream, 1);
            current->index = g_strdup(line + 12);
            g_ptr_array_add(all, current);
        } else if (!current) {
            continue;
        } else if (g_str_has_prefix(line, "Mute: ")) {
            current->muted = g_str_equal(line + 6, "yes");
        } else if (g_str_has_prefix(line, "Volume: ")) {
            current->volume = first_percent(line);
        } else if ((value = property(line, "application.name"))) {
            g_free(current->app);
            current->app = value;
        } else if (!current->app && (value = property(line, "media.name"))) {
            current->app = value;
        } else if ((value = property(line, "application.icon_name"))) {
            g_free(current->icon);
            current->icon = value;
        }
    }
    return all;
}

/* High quality (A2DP, LE audio) or headset (HFP/HSP) profile; 0 for others such as "off". */
static int profile_mode(const char *id) {
    if (g_str_has_prefix(id, "a2dp") || g_str_has_prefix(id, "bap-sink")) return 1;
    if (strstr(id, "headset") || strstr(id, "hfp") || strstr(id, "hsp") || g_str_has_prefix(id, "bap-duplex")) return 2;
    return 0;
}

/* Bluetooth cards that offer both modes, from "pactl list cards". */
static GPtrArray *cards(void) {
    GPtrArray *all = g_ptr_array_new_with_free_func(card_free);
    g_autofree char *out = pactl("list", "cards");
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    Card *c = NULL;
    gboolean in_profiles = FALSE;
    for (char **it = lines; *it; ++it) {
        int indent = 0;
        while ((*it)[indent] == '\t') ++indent;
        char *line = g_strstrip(*it), *value;
        if (g_str_has_prefix(line, "Card #")) {
            c = g_new0(Card, 1);
            g_ptr_array_add(all, c);
            in_profiles = FALSE;
            continue;
        }
        if (!c) continue;
        if (indent == 1) in_profiles = g_str_equal(line, "Profiles:");
        if (indent == 1 && g_str_has_prefix(line, "Name: ")) {
            c->name = g_strdup(line + 6);
        } else if (indent == 1 && g_str_has_prefix(line, "Active Profile: ")) {
            c->active = g_strdup(line + 16);
        } else if (in_profiles && indent == 2) {
            char *colon = strstr(line, ": ");
            if (!colon || strstr(line, "available: no")) continue;
            g_autofree char *id = g_strndup(line, colon - line);
            int mode = profile_mode(id);
            char **slot = mode == 1 ? &c->music : mode == 2 ? &c->headset : NULL;
            /* The plain profile lets the server pick the codec; otherwise take the first one offered. */
            if (slot && (!*slot || g_str_equal(id, "a2dp-sink") || g_str_equal(id, "headset-head-unit"))) {
                g_free(*slot);
                *slot = g_strdup(id);
            }
        } else if (!c->description && (value = property(line, "device.description"))) {
            c->description = value;
        } else if (!c->path && (value = property(line, "api.bluez5.path"))) {
            c->path = value;
        }
    }
    for (guint i = all->len; i-- > 0;) {
        Card *k = g_ptr_array_index(all, i);
        if (!k->name || !g_str_has_prefix(k->name, "bluez_card.") || (!k->music && !k->headset))
            g_ptr_array_remove_index(all, i);
    }
    return all;
}

static void collect(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)data; (void)cancel;
    Snapshot *s = g_new0(Snapshot, 1);
    s->sink = pactl("get-default-sink", NULL);
    s->source = pactl("get-default-source", NULL);
    s->have = s->sink != NULL;
    g_autofree char *v = pactl("get-sink-volume", "@DEFAULT_SINK@");
    g_autofree char *m = pactl("get-sink-mute", "@DEFAULT_SINK@");
    g_autofree char *iv = pactl("get-source-volume", "@DEFAULT_SOURCE@");
    g_autofree char *im = pactl("get-source-mute", "@DEFAULT_SOURCE@");
    s->sink_volume = first_percent(v);
    s->sink_muted = m && strstr(m, "yes");
    s->source_volume = first_percent(iv);
    s->source_muted = im && strstr(im, "yes");
    s->sinks = devices("sinks");
    s->sources = devices("sources");
    s->streams = streams();
    s->cards = cards();
    g_task_return_pointer(task, s, snapshot_free);
}

static void refresh(void);

static const char *volume_icon(int volume, gboolean muted) {
    if (muted || volume == 0) return "audio-volume-muted-symbolic";
    if (volume < 34) return "audio-volume-low-symbolic";
    if (volume < 67) return "audio-volume-medium-symbolic";
    return "audio-volume-high-symbolic";
}

static const char *mic_icon(int volume, gboolean muted) {
    if (muted || volume == 0) return "microphone-sensitivity-muted-symbolic";
    if (volume < 34) return "microphone-sensitivity-low-symbolic";
    if (volume < 67) return "microphone-sensitivity-medium-symbolic";
    return "microphone-sensitivity-high-symbolic";
}

static void set_scale(GtkWidget *scale, int value) {
    if (!scale) return;
    g_signal_handlers_block_matched(scale, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, (gpointer)"fg-sound");
    gtk_range_set_value(GTK_RANGE(scale), value);
    g_signal_handlers_unblock_matched(scale, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, (gpointer)"fg-sound");
}

static void draw_sliders(void) {
    if (!out_scale) return;
    if (!now) {
        gtk_widget_hide(column);
        return;
    }
    if (g_get_monotonic_time() > user_until) {
        set_scale(out_scale, now->sink_volume);
        set_scale(in_scale, now->source_volume);
    }
    gtk_button_set_image(GTK_BUTTON(out_mute), gtk_image_new_from_icon_name(
        volume_icon(now->sink_volume, now->sink_muted), GTK_ICON_SIZE_BUTTON));
    gtk_button_set_image(GTK_BUTTON(in_mute), gtk_image_new_from_icon_name(
        mic_icon(now->source_volume, now->source_muted), GTK_ICON_SIZE_BUTTON));
    GtkWidget *pairs[][2] = {{out_mute, out_scale}, {in_mute, in_scale}};
    gboolean muted[] = {now->sink_muted, now->source_muted};
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 2; k++) {
            GtkStyleContext *context = gtk_widget_get_style_context(pairs[i][k]);
            if (muted[i]) gtk_style_context_add_class(context, "muted");
            else gtk_style_context_remove_class(context, "muted");
        }
    gtk_widget_set_visible(in_row, now->sources->len > 0);
    gtk_widget_set_visible(column, now->have);
}

static void collected(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source; (void)data;
    collecting = FALSE;
    Snapshot *s = g_task_propagate_pointer(G_TASK(result), NULL);
    if (s) {
        snapshot_free(now);
        now = s;
        draw_sliders();
        status_changed();
    }
    if (dirty) refresh();
}

static void refresh(void) {
    if (collecting) {
        dirty = TRUE;
        return;
    }
    dirty = FALSE;
    collecting = TRUE;
    GTask *task = g_task_new(NULL, NULL, collected, NULL);
    g_task_run_in_thread(task, collect);
    g_object_unref(task);
}

static gboolean refresh_due(gpointer data) {
    (void)data;
    refresh_source = 0;
    refresh();
    return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
    if (refresh_source) g_source_remove(refresh_source);
    refresh_source = g_timeout_add(120, refresh_due, NULL);
}

/* ---- Following changes ---- */

static GSubprocess *events;
static GDataInputStream *lines;
static guint restarts;

static void follow(void);

static gboolean follow_again(gpointer data) {
    (void)data;
    follow();
    return G_SOURCE_REMOVE;
}

static void event_line(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source), result, NULL, NULL);
    if (!line) {
        /* pactl ended, for example while the sound server restarts: try again in a moment. */
        g_clear_object(&lines);
        g_clear_object(&events);
        if (restarts++ < 30) g_timeout_add_seconds(2, follow_again, NULL);
        refresh_soon();
        return;
    }
    if (strstr(line, "sink") || strstr(line, "source") || strstr(line, "server") || strstr(line, "card"))
        refresh_soon();
    g_free(line);
    g_data_input_stream_read_line_async(lines, G_PRIORITY_DEFAULT, NULL, event_line, NULL);
}

static void die_with_shell(gpointer data) {
    (void)data;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}

static void follow(void) {
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                              G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);
    g_subprocess_launcher_set_child_setup(launcher, die_with_shell, NULL, NULL);
    events = g_subprocess_launcher_spawn(launcher, NULL, "pactl", "subscribe", NULL);
    g_object_unref(launcher);
    if (!events) return;
    lines = g_data_input_stream_new(g_subprocess_get_stdout_pipe(events));
    g_data_input_stream_read_line_async(lines, G_PRIORITY_DEFAULT, NULL, event_line, NULL);
}

/* ---- Changing things ---- */

static void run(const char *a, const char *b, const char *c) {
    const char *argv[] = {"pactl", a, b, c, NULL};
    GError *error = NULL;
    GSubprocess *child = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    if (!child) {
        g_warning("pactl: %s", error->message);
        g_error_free(error);
        return;
    }
    g_object_unref(child);
}

static int wanted_out = -1, wanted_in = -1;
static guint apply_source;

static gboolean apply_volume(gpointer data) {
    (void)data;
    apply_source = 0;
    char text[16];
    if (wanted_out >= 0) {
        g_snprintf(text, sizeof text, "%d%%", wanted_out);
        run("set-sink-volume", "@DEFAULT_SINK@", text);
        if (now) now->sink_volume = wanted_out;
        if (now && now->sink_muted && wanted_out > 0) run("set-sink-mute", "@DEFAULT_SINK@", "0");
    }
    if (wanted_in >= 0) {
        g_snprintf(text, sizeof text, "%d%%", wanted_in);
        run("set-source-volume", "@DEFAULT_SOURCE@", text);
        if (now) now->source_volume = wanted_in;
    }
    wanted_out = wanted_in = -1;
    status_changed();
    return G_SOURCE_REMOVE;
}

static void volume_moved(GtkRange *range, gpointer data) {
    (void)data;
    user_until = g_get_monotonic_time() + 600000;
    int value = (int)gtk_range_get_value(range);
    if (GTK_WIDGET(range) == out_scale) wanted_out = value;
    else wanted_in = value;
    if (!apply_source) apply_source = g_timeout_add(40, apply_volume, NULL);
}

void status_sound_step(int delta) {
    if (!now || !now->have) return;
    int value = CLAMP(now->sink_volume + delta, 0, 100);
    wanted_out = value;
    now->sink_volume = value;
    user_until = 0;
    draw_sliders();
    if (!apply_source) apply_source = g_timeout_add(40, apply_volume, NULL);
}

static void mute_clicked(GtkButton *button, gpointer data) {
    (void)data;
    gboolean output = GTK_WIDGET(button) == out_mute;
    run(output ? "set-sink-mute" : "set-source-mute", output ? "@DEFAULT_SINK@" : "@DEFAULT_SOURCE@", "toggle");
    if (now) {
        if (output) now->sink_muted = !now->sink_muted;
        else now->source_muted = !now->source_muted;
    }
    draw_sliders();
    status_changed();
}

static void choose_device(GtkButton *button, gpointer data) {
    gboolean output = GPOINTER_TO_INT(data);
    const char *name = g_object_get_data(G_OBJECT(button), "fg-device");
    run(output ? "set-default-sink" : "set-default-source", name, NULL);
    if (now) {
        char **slot = output ? &now->sink : &now->source;
        g_free(*slot);
        *slot = g_strdup(name);
    }
    status_changed();
    refresh_soon();
}

/* A headset offering only one mode (often after the sound service restarted) gets the other back when
 * BlueZ reconnects it. */
static void reconnected(GObject *source, GAsyncResult *res, gpointer data) {
    (void)data;
    g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    refresh_soon();
}
static void disconnected(GObject *source, GAsyncResult *res, gpointer path) {
    g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    g_dbus_connection_call(G_DBUS_CONNECTION(source), "org.bluez", path, "org.bluez.Device1", "Connect", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 30000, NULL, reconnected, NULL);
    g_free(path);
}

static void choose_mode(GtkButton *button, gpointer data) {
    (void)data;
    const char *path = g_object_get_data(G_OBJECT(button), "fg-path");
    if (!g_object_get_data(G_OBJECT(button), "fg-profile")) {
        GDBusConnection *bus = path ? g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL) : NULL;
        if (bus)
            g_dbus_connection_call(bus, "org.bluez", path, "org.bluez.Device1", "Disconnect", NULL, NULL,
                                   G_DBUS_CALL_FLAGS_NONE, 15000, NULL, disconnected, g_strdup(path));
        g_clear_object(&bus);
        return;
    }
    run("set-card-profile", g_object_get_data(G_OBJECT(button), "fg-card"),
        g_object_get_data(G_OBJECT(button), "fg-profile"));
    refresh_soon();
}

/* Each Bluetooth headset: high quality playback or headset mode with its microphone, as GNOME offers. */
static void mode_list(GtkWidget *box) {
    for (guint i = 0; now->cards && i < now->cards->len; i++) {
        Card *c = g_ptr_array_index(now->cards, i);
        g_autofree char *heading = g_strdup_printf("%s mode", c->description ? c->description : "Headphone");
        status_menu_heading(box, heading);
        const char *profiles[] = {c->music, c->headset};
        const char *icons[] = {"audio-headphones-symbolic", "audio-headset-symbolic"};
        const char *titles[] = {"High quality", "Headset"};
        const char *details[] = {"Music and video, no microphone", "Calls with microphone"};
        for (int m = 0; m < 2; m++) {
            gboolean on = c->active && profile_mode(c->active) == m + 1;
            GtkWidget *row = status_menu_row(box, icons[m], titles[m],
                                             profiles[m] ? details[m] : "Unavailable, click to reconnect", on);
            g_object_set_data_full(G_OBJECT(row), "fg-path", g_strdup(c->path), g_free);
            g_object_set_data_full(G_OBJECT(row), "fg-card", g_strdup(c->name), g_free);
            g_object_set_data_full(G_OBJECT(row), "fg-profile", g_strdup(profiles[m]), g_free);
            g_signal_connect(row, "clicked", G_CALLBACK(choose_mode), NULL);
        }
    }
}

static void stream_moved(GtkRange *range, gpointer data) {
    (void)data;
    status_menu_hold();
    char text[16];
    g_snprintf(text, sizeof text, "%d%%", (int)gtk_range_get_value(range));
    run("set-sink-input-volume", g_object_get_data(G_OBJECT(range), "fg-stream"), text);
}

static void stream_mute(GtkButton *button, gpointer data) {
    (void)data;
    run("set-sink-input-mute", g_object_get_data(G_OBJECT(button), "fg-stream"), "toggle");
    refresh_soon();
}

static void device_list(GtkWidget *box, GPtrArray *list, const char *active, gboolean output) {
    for (guint i = 0; i < list->len; i++) {
        Device *d = g_ptr_array_index(list, i);
        const char *icon = output ? (strstr(d->name, "bluez") ? "audio-headphones-symbolic" : "audio-speakers-symbolic")
                                  : "audio-input-microphone-symbolic";
        GtkWidget *row = status_menu_row(box, icon, d->description ? d->description : d->name, NULL,
                                         g_strcmp0(d->name, active) == 0);
        g_object_set_data_full(G_OBJECT(row), "fg-device", g_strdup(d->name), g_free);
        g_signal_connect(row, "clicked", G_CALLBACK(choose_device), GINT_TO_POINTER(output));
    }
    if (!list->len) status_menu_heading(box, output ? "No output devices" : "No input devices");
}

static void output_menu(GtkWidget *box, gpointer data) {
    (void)data;
    if (!now) return;
    status_menu_heading(box, "OUTPUT DEVICE");
    device_list(box, now->sinks, now->sink, TRUE);
    mode_list(box);
    if (now->streams->len) {
        status_menu_heading(box, "APPS");
        for (guint i = 0; i < now->streams->len; i++) {
            Stream *s = g_ptr_array_index(now->streams, i);
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            status_style(row, "fg-qs-app-row");
            GtkWidget *mute = gtk_button_new();
            gtk_button_set_relief(GTK_BUTTON(mute), GTK_RELIEF_NONE);
            status_style(mute, "fg-qs-slider-icon");
            if (s->muted) status_style(mute, "muted");
            GIcon *icon = status_icon(s->icon ? s->icon : "audio-x-generic-symbolic", "audio-x-generic-symbolic");
            GtkWidget *image = gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_BUTTON);
            gtk_image_set_pixel_size(GTK_IMAGE(image), 18);
            g_object_unref(icon);
            gtk_container_add(GTK_CONTAINER(mute), image);
            g_autofree char *name = g_strdup_printf("%s %s", s->muted ? "Unmute" : "Mute", s->app ? s->app : "app");
            gtk_widget_set_tooltip_text(mute, name);
            atk_object_set_name(gtk_widget_get_accessible(mute), name);
            g_object_set_data_full(G_OBJECT(mute), "fg-stream", g_strdup(s->index), g_free);
            g_signal_connect(mute, "clicked", G_CALLBACK(stream_mute), NULL);
            gtk_box_pack_start(GTK_BOX(row), mute, FALSE, FALSE, 0);
            GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
            GtkWidget *label = gtk_label_new(s->app ? s->app : "Unknown app");
            gtk_label_set_xalign(GTK_LABEL(label), 0);
            gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(label), 1); /* fill the width given, never widen the panel */
            status_style(label, "fg-qs-app-name");
            gtk_box_pack_start(GTK_BOX(text), label, FALSE, FALSE, 0);
            GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
            gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
            gtk_range_set_value(GTK_RANGE(scale), MIN(s->volume, 100));
            status_style(scale, "fg-qs-slider");
            if (s->muted) status_style(scale, "muted");
            g_autofree char *accessible = g_strdup_printf("%s volume", s->app ? s->app : "App");
            atk_object_set_name(gtk_widget_get_accessible(scale), accessible);
            g_object_set_data_full(G_OBJECT(scale), "fg-stream", g_strdup(s->index), g_free);
            g_signal_connect(scale, "value-changed", G_CALLBACK(stream_moved), NULL);
            gtk_box_pack_start(GTK_BOX(text), scale, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
        }
    }
    status_menu_settings(box, "Sound Settings", "sound");
}

static void input_menu(GtkWidget *box, gpointer data) {
    (void)data;
    if (!now) return;
    status_menu_heading(box, "INPUT DEVICE");
    device_list(box, now->sources, now->source, FALSE);
    status_menu_settings(box, "Sound Settings", "sound");
}

static void sliders_gone(GtkWidget *widget, gpointer data) {
    (void)widget; (void)data;
    out_scale = in_scale = out_mute = in_mute = in_row = column = NULL;
    out_menu = in_menu = NULL;
}

static GtkWidget *slider_row(const char *name, gboolean output, GtkWidget **mute, GtkWidget **scale, Expander *menu,
                             GtkWidget *column) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    status_style(row, "fg-qs-slider-row");
    *mute = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(*mute), GTK_RELIEF_NONE);
    gtk_button_set_always_show_image(GTK_BUTTON(*mute), TRUE);
    status_style(*mute, "fg-qs-slider-icon");
    g_autofree char *tip = g_strdup_printf("Mute or unmute the %s", output ? "output" : "microphone");
    gtk_widget_set_tooltip_text(*mute, tip);
    atk_object_set_name(gtk_widget_get_accessible(*mute), output ? "Mute output" : "Mute input");
    g_signal_connect(*mute, "clicked", G_CALLBACK(mute_clicked), NULL);
    gtk_box_pack_start(GTK_BOX(row), *mute, FALSE, FALSE, 0);
    *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(*scale), FALSE);
    gtk_widget_set_hexpand(*scale, TRUE);
    status_style(*scale, "fg-qs-slider");
    atk_object_set_name(gtk_widget_get_accessible(*scale), name);
    g_signal_connect_data(*scale, "value-changed", G_CALLBACK(volume_moved), (gpointer)"fg-sound", NULL, 0);
    gtk_box_pack_start(GTK_BOX(row), *scale, TRUE, TRUE, 0);
    GtkWidget *arrow = status_expander_arrow(menu);
    status_style(arrow, "fg-qs-slider-row-arrow");
    gtk_box_pack_start(GTK_BOX(row), arrow, FALSE, FALSE, 0);
    GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(wrap), row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(wrap), status_expander_revealer(menu), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(column), wrap, FALSE, FALSE, 0);
    return wrap;
}

static gboolean draw_later(gpointer data) {
    (void)data;
    draw_sliders();
    return G_SOURCE_REMOVE;
}

GtkWidget *status_sound_sliders(void) {
    column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    out_menu = status_expander_new("Sound Output", "audio-speakers-symbolic", output_menu, NULL);
    in_menu = status_expander_new("Sound Input", "audio-input-microphone-symbolic", input_menu, NULL);
    slider_row("Output volume", TRUE, &out_mute, &out_scale, out_menu, column);
    in_row = slider_row("Input volume", FALSE, &in_mute, &in_scale, in_menu, column);
    gtk_widget_set_no_show_all(in_row, FALSE);
    g_signal_connect(column, "destroy", G_CALLBACK(sliders_gone), NULL);
    user_until = 0;
    if (now) {
        set_scale(out_scale, now->sink_volume);
        set_scale(in_scale, now->source_volume);
    }
    g_idle_add(draw_later, NULL);
    refresh_soon();
    return column;
}

const char *status_sound_icon(void) {
    if (!now || !now->have) return NULL;
    return volume_icon(now->sink_volume, now->sink_muted);
}

void status_sound_init(void) {
    follow();
    refresh();
}
