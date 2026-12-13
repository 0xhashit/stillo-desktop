/* Settings > Sound: output and input devices as rows to pick from, volume and balance, a live input
 * level, each app's volume, alert sounds, and sound card profiles under Advanced. It reads and writes
 * PulseAudio (PipeWire's pulse server) through pactl, as the status panel does, and follows
 * `pactl subscribe` so a plugged headset or a change made elsewhere shows up while the page is open. */
#include "settings.h"
#include <gio/gdesktopappinfo.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>

typedef struct {
    char *name, *description, *port, *bus, *form, *factory, *map;
    int volumes[2], channels;
    gboolean muted;
} Device;
typedef struct {
    char *index, *app, *sink, *icon, *id, *binary;
    int volume;
    gboolean muted;
} Stream;
typedef struct {
    char *name, *description, *active, *bus, *path;
    GPtrArray *profiles, *labels;
} Card;
typedef struct {
    char *sink, *source;
    GPtrArray *sinks, *sources, *streams, *cards;
    int autoswitch; /* WirePlumber's switch to headset mode while an app records: 1 on, 0 off, -1 unknown */
} Snapshot;

static void device_free(gpointer data) {
    Device *d = data;
    g_free(d->name);
    g_free(d->description);
    g_free(d->port);
    g_free(d->bus);
    g_free(d->form);
    g_free(d->factory);
    g_free(d->map);
    g_free(d);
}
static void stream_free(gpointer data) {
    Stream *s = data;
    g_free(s->index);
    g_free(s->app);
    g_free(s->sink);
    g_free(s->icon);
    g_free(s->id);
    g_free(s->binary);
    g_free(s);
}
static void card_free(gpointer data) {
    Card *c = data;
    g_free(c->name);
    g_free(c->description);
    g_free(c->active);
    g_free(c->bus);
    g_free(c->path);
    g_ptr_array_unref(c->profiles);
    g_ptr_array_unref(c->labels);
    g_free(c);
}
static void snapshot_free(gpointer data) {
    Snapshot *s = data;
    g_free(s->sink);
    g_free(s->source);
    g_ptr_array_unref(s->sinks);
    g_ptr_array_unref(s->sources);
    g_ptr_array_unref(s->streams);
    g_ptr_array_unref(s->cards);
    g_free(s);
}

/* ---- Reading, off the main thread ---- */

static char *pactl(const char *action, const char *what) {
    char *args[] = {"pactl", (char *)action, (char *)what, NULL};
    char **env = g_environ_setenv(g_get_environ(), "LC_ALL", "C", TRUE);
    char *out = NULL;
    int status = 0;
    gboolean ok = g_spawn_sync(NULL, args, env, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                               &out, NULL, &status, NULL);
    g_strfreev(env);
    if (!ok || !g_spawn_check_wait_status(status, NULL)) {
        g_free(out);
        return NULL;
    }
    return g_strstrip(out);
}

/* A property value from "pactl list": key = "value". */
static char *property(const char *line, const char *key) {
    if (!g_str_has_prefix(line, key) || !g_str_has_prefix(line + strlen(key), " = \""))
        return NULL;
    const char *start = line + strlen(key) + 4;
    const char *end = strrchr(start, '"');
    return end ? g_strndup(start, end - start) : NULL;
}
static void take(char **field, char *value) {
    g_free(*field);
    *field = value;
}

/* The percentages of "Volume: front-left: 26214 /  40% / -23.88 dB,   front-right: ...". */
static int percents(const char *line, int *out, int max) {
    int n = 0;
    for (const char *p = strchr(line, '%'); p && n < 32; p = strchr(p + 1, '%')) {
        const char *start = p;
        while (start > line && g_ascii_isdigit(start[-1]))
            --start;
        if (n < max)
            out[n] = atoi(start);
        ++n;
    }
    return n;
}

/* "pactl list sinks|sources" in the C locale. Monitors of outputs are left out of the inputs. */
static GPtrArray *read_devices(const char *kind) {
    GPtrArray *all = g_ptr_array_new_with_free_func(device_free);
    g_autofree char *out = pactl("list", kind);
    if (!out)
        return all;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    Device *d = NULL;
    for (char **it = lines; *it; ++it) {
        char *line = g_strstrip(*it), *value;
        if (g_str_has_prefix(line, "Sink #") || g_str_has_prefix(line, "Source #")) {
            d = NULL;
        } else if (g_str_has_prefix(line, "Name: ")) {
            d = NULL;
            if (g_str_has_suffix(line, ".monitor"))
                continue;
            d = g_new0(Device, 1);
            d->name = g_strdup(line + 6);
            g_ptr_array_add(all, d);
        } else if (!d) {
            continue;
        } else if (!d->description && g_str_has_prefix(line, "Description: ")) {
            d->description = g_strdup(line + 13);
        } else if (g_str_has_prefix(line, "Mute: ")) {
            d->muted = g_str_equal(line + 6, "yes");
        } else if (g_str_has_prefix(line, "Volume: ")) {
            d->channels = percents(line, d->volumes, 2);
        } else if (g_str_has_prefix(line, "Channel Map: ")) {
            take(&d->map, g_strdup(line + 13));
        } else if (g_str_has_prefix(line, "Active Port: ")) {
            take(&d->port, g_ascii_strdown(line + 13, -1));
        } else if ((value = property(line, "device.bus"))) {
            take(&d->bus, value);
        } else if ((value = property(line, "device.form_factor"))) {
            take(&d->form, value);
        } else if ((value = property(line, "factory.name"))) {
            take(&d->factory, value);
        }
    }
    return all;
}

/* "pactl list sink-inputs": each app's stream with its output, volume and mute. */
static GPtrArray *read_streams(void) {
    GPtrArray *all = g_ptr_array_new_with_free_func(stream_free);
    g_autoptr(GHashTable) sinks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autofree char *short_sinks = NULL;
    {
        char *args[] = {"pactl", "list", "short", "sinks", NULL};
        g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &short_sinks,
                     NULL, NULL, NULL);
    }
    g_auto(GStrv) rows = g_strsplit(short_sinks ? short_sinks : "", "\n", -1);
    for (char **r = rows; *r; ++r) {
        g_auto(GStrv) f = g_strsplit(*r, "\t", 3);
        if (f[0] && f[1])
            g_hash_table_insert(sinks, g_strdup(f[0]), g_strdup(f[1]));
    }
    g_autofree char *out = pactl("list", "sink-inputs");
    if (!out)
        return all;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    Stream *s = NULL;
    for (char **it = lines; *it; ++it) {
        char *line = g_strstrip(*it), *value;
        if (g_str_has_prefix(line, "Sink Input #")) {
            s = g_new0(Stream, 1);
            s->index = g_strdup(line + 12);
            g_ptr_array_add(all, s);
        } else if (!s) {
            continue;
        } else if (g_str_has_prefix(line, "Sink: ")) {
            take(&s->sink, g_strdup(g_hash_table_lookup(sinks, line + 6)));
        } else if (g_str_has_prefix(line, "Mute: ")) {
            s->muted = g_str_equal(line + 6, "yes");
        } else if (g_str_has_prefix(line, "Volume: ")) {
            int v[2] = {0, 0};
            int n = percents(line, v, 2);
            s->volume = n > 1 ? MAX(v[0], v[1]) : v[0];
        } else if ((value = property(line, "application.name"))) {
            take(&s->app, value);
        } else if (!s->app && (value = property(line, "media.name"))) {
            s->app = value;
        } else if ((value = property(line, "application.icon_name"))) {
            take(&s->icon, value);
        } else if ((value = property(line, "application.id"))) {
            take(&s->id, value);
        } else if ((value = property(line, "application.process.binary"))) {
            take(&s->binary, value);
        }
    }
    return all;
}

/* "pactl list cards": each card's profiles (such as stereo output or headset) and the active one. */
static GPtrArray *read_cards(void) {
    GPtrArray *all = g_ptr_array_new_with_free_func(card_free);
    g_autofree char *out = pactl("list", "cards");
    if (!out)
        return all;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    Card *c = NULL;
    gboolean in_profiles = FALSE;
    for (char **it = lines; *it; ++it) {
        int indent = 0;
        while ((*it)[indent] == '\t')
            ++indent;
        char *line = g_strstrip(*it), *value;
        if (g_str_has_prefix(line, "Card #")) {
            c = g_new0(Card, 1);
            c->profiles = g_ptr_array_new_with_free_func(g_free);
            c->labels = g_ptr_array_new_with_free_func(g_free);
            g_ptr_array_add(all, c);
            in_profiles = FALSE;
            continue;
        }
        if (!c)
            continue;
        if (indent == 1)
            in_profiles = g_str_equal(line, "Profiles:");
        if (indent == 1 && g_str_has_prefix(line, "Name: ")) {
            take(&c->name, g_strdup(line + 6));
        } else if (indent == 1 && g_str_has_prefix(line, "Active Profile: ")) {
            take(&c->active, g_strdup(line + 16));
        } else if (in_profiles && indent == 2) {
            /* "output:analog-stereo: Analog Stereo Output (sinks: 1, ..., available: yes)" */
            char *colon = strstr(line, ": ");
            if (!colon || strstr(line, "available: no"))
                continue;
            g_ptr_array_add(c->profiles, g_strndup(line, colon - line));
            char *paren = strstr(colon, " (sinks:");
            g_ptr_array_add(c->labels, paren ? g_strndup(colon + 2, paren - colon - 2) : g_strdup(colon + 2));
        } else if (!c->description && (value = property(line, "device.description"))) {
            c->description = value;
        } else if ((value = property(line, "device.bus"))) {
            take(&c->bus, value);
        } else if ((value = property(line, "api.bluez5.path"))) {
            take(&c->path, value);
        }
    }
    return all;
}

/* WirePlumber's bluetooth.autoswitch-to-headset-profile, as "wpctl settings KEY" prints it ("Value: true"). */
static int read_autoswitch(void) {
    char *args[] = {"wpctl", "settings", "bluetooth.autoswitch-to-headset-profile", NULL};
    g_autofree char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL,
                      &status, NULL) ||
        !g_spawn_check_wait_status(status, NULL) || !out)
        return -1;
    return strstr(out, "Value: true") ? 1 : strstr(out, "Value: false") ? 0 : -1;
}

static void collect(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source;
    (void)data;
    (void)cancel;
    Snapshot *s = g_new0(Snapshot, 1);
    s->sink = pactl("get-default-sink", NULL);
    s->source = pactl("get-default-source", NULL);
    s->sinks = read_devices("sinks");
    s->sources = read_devices("sources");
    s->streams = read_streams();
    s->cards = read_cards();
    s->autoswitch = read_autoswitch();
    g_task_return_pointer(task, s, snapshot_free);
}

/* ---- Writing ---- */

static void audio_done(GObject *source, GAsyncResult *res, gpointer update) {
    GError *err = NULL;
    char *message = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), res, NULL, &message, &err);
    if (!ok || !g_subprocess_get_successful(G_SUBPROCESS(source))) {
        fg_error(err                   ? err->message
                 : message && *message ? g_strstrip(message)
                                       : "The sound setting could not be applied.");
        fg_refresh_later();
    } else if (GPOINTER_TO_INT(update))
        fg_refresh_later();
    g_clear_error(&err);
    g_free(message);
}
/* pactl with up to three arguments after the operation; NULL ends the list early. */
static void audio_set(gboolean update, const char *operation, const char *a, const char *b, const char *c) {
    const char *argv[] = {"pactl", operation, a, b, c, NULL};
    GError *err = NULL;
    GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDERR_PIPE, &err);
    if (!p) {
        fg_error(err->message);
        g_error_free(err);
        return;
    }
    g_subprocess_communicate_utf8_async(p, NULL, NULL, audio_done, GINT_TO_POINTER(update));
    g_object_unref(p);
}

/* A slider applies its value shortly after it stops moving, so dragging does not queue pactl runs. */
typedef void (*Apply)(GtkRange *range);
static gboolean apply_later(gpointer data) {
    GtkRange *range = data;
    g_object_set_data(G_OBJECT(range), "fg-timer", NULL);
    ((Apply)g_object_get_data(G_OBJECT(range), "fg-apply"))(range);
    return G_SOURCE_REMOVE;
}
static void slider_moved(GtkRange *range, gpointer apply) {
    g_object_set_data(G_OBJECT(range), "fg-apply", apply);
    guint id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(range), "fg-timer"));
    if (id)
        g_source_remove(id);
    id = g_timeout_add_full(G_PRIORITY_DEFAULT, 90, apply_later, g_object_ref(range), g_object_unref);
    g_object_set_data(G_OBJECT(range), "fg-timer", GUINT_TO_POINTER(id));
}
static void slider_gone(GtkWidget *range, gpointer data) {
    (void)data;
    guint id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(range), "fg-timer"));
    if (id)
        g_source_remove(id);
    g_object_set_data(G_OBJECT(range), "fg-timer", NULL);
}

/* The default output's volume and left/right balance. Balance b in [-1, 1] lowers one side:
 * left = v * (1 - max(b, 0)), right = v * (1 + min(b, 0)). */
static struct {
    GtkWidget *volume, *balance;
    gboolean stereo;
} output;
static void apply_output(GtkRange *range) {
    (void)range;
    if (!output.volume)
        return;
    double v = gtk_range_get_value(GTK_RANGE(output.volume));
    double b = output.balance ? gtk_range_get_value(GTK_RANGE(output.balance)) / 100.0 : 0;
    if (fabs(b) < 0.04) /* the centre detent */
        b = 0;
    if (!output.stereo || !output.balance) {
        g_autofree char *pct = g_strdup_printf("%.0f%%", v);
        audio_set(FALSE, "set-sink-volume", "@DEFAULT_SINK@", pct, NULL);
        return;
    }
    g_autofree char *left = g_strdup_printf("%.0f%%", v * (1 - MAX(b, 0)));
    g_autofree char *right = g_strdup_printf("%.0f%%", v * (1 + MIN(b, 0)));
    audio_set(FALSE, "set-sink-volume", "@DEFAULT_SINK@", left, right);
}
static void apply_input(GtkRange *range) {
    g_autofree char *pct = g_strdup_printf("%.0f%%", gtk_range_get_value(range));
    audio_set(FALSE, "set-source-volume", "@DEFAULT_SOURCE@", pct, NULL);
}
static void apply_stream(GtkRange *range) {
    g_autofree char *pct = g_strdup_printf("%.0f%%", gtk_range_get_value(range));
    audio_set(FALSE, "set-sink-input-volume", g_object_get_data(G_OBJECT(range), "stream"), pct, NULL);
}
static void output_gone(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    output.volume = output.balance = NULL;
}

static void mute_toggled(GtkToggleButton *button, gpointer operation) {
    const char *target = g_object_get_data(G_OBJECT(button), "target");
    audio_set(FALSE, operation, target, gtk_toggle_button_get_active(button) ? "1" : "0", NULL);
    if (g_object_get_data(G_OBJECT(button), "fg-icon-mute"))
        gtk_button_set_image(GTK_BUTTON(button),
                             gtk_image_new_from_icon_name(gtk_toggle_button_get_active(button)
                                                              ? "audio-volume-muted-symbolic"
                                                              : "audio-volume-high-symbolic",
                                                          GTK_ICON_SIZE_BUTTON));
}

static void device_chosen(GtkButton *button, gpointer input) {
    if (g_object_get_data(G_OBJECT(button), "fg-active"))
        return;
    audio_set(TRUE, GPOINTER_TO_INT(input) ? "set-default-source" : "set-default-sink",
              g_object_get_data(G_OBJECT(button), "device"), NULL, NULL);
}
static void stream_routed(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || g_strcmp0(id, g_object_get_data(G_OBJECT(box), "fg-current")) == 0)
        return;
    audio_set(TRUE, "move-sink-input", g_object_get_data(G_OBJECT(box), "stream"), id, NULL);
}
static void profile_chosen(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (!id || g_strcmp0(id, g_object_get_data(G_OBJECT(box), "fg-current")) == 0)
        return;
    audio_set(TRUE, "set-card-profile", g_object_get_data(G_OBJECT(box), "card"), id, NULL);
}

/* ---- Widgets ---- */

static gboolean has_icon(const char *name) {
    return name && *name && gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), name);
}

/* What a device is, from its port, form factor and bus: an icon and a word for the row. */
static void describe(const Device *d, gboolean input, const char **icon, const char **kind) {
    const char *port = d->port ? d->port : "", *form = d->form ? d->form : "", *bus = d->bus ? d->bus : "";
    *icon = input ? "audio-input-microphone-symbolic" : "audio-speakers-symbolic";
    *kind = input ? "Microphone" : "Speakers";
    if (g_str_equal(bus, "bluetooth")) {
        *icon = g_str_equal(form, "headset") || input ? "audio-headset-symbolic" : "audio-headphones-symbolic";
        *kind = "Bluetooth";
    } else if (strstr(port, "hdmi") || strstr(port, "displayport") || g_str_equal(form, "tv")) {
        *icon = "video-display-symbolic";
        *kind = strstr(port, "displayport") ? "DisplayPort" : "HDMI";
    } else if (strstr(port, "headset") || g_str_equal(form, "headset")) {
        *icon = "audio-headset-symbolic";
        *kind = "Headset";
    } else if (strstr(port, "headphone") || g_str_equal(form, "headphone")) {
        *icon = "audio-headphones-symbolic";
        *kind = "Headphones";
    } else if (g_str_equal(bus, "usb")) {
        *kind = "USB";
    } else if (g_str_equal(form, "internal") || g_str_equal(bus, "pci")) {
        *kind = input ? "Built-in microphone" : "Built-in speakers";
    } else if (strstr(port, "line")) {
        *kind = input ? "Line in" : "Line out";
    } else if (d->factory && strstr(d->factory, "null")) {
        *kind = "Virtual device";
    }
    if (!has_icon(*icon))
        *icon = "audio-card-symbolic";
}

static GtkWidget *image(const char *icon, int pixels, const char *style) {
    GtkWidget *w = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(w), pixels);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    return w;
}
static GtkWidget *text(const char *s, const char *style) {
    GtkWidget *w = gtk_label_new(s);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    return w;
}

/* A device the user picks by clicking its row; the one in use carries a check mark. */
static void device_rows(GtkWidget *group, GPtrArray *devices, const char *active, gboolean input) {
    for (guint i = 0; i < devices->len; ++i) {
        Device *d = devices->pdata[i];
        const char *icon, *kind;
        describe(d, input, &icon, &kind);
        const char *title = d->description ? d->description : d->name;
        gboolean on = g_strcmp0(d->name, active) == 0;
        GtkWidget *button = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-choice");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-icon-tile");
        if (on)
            gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-active");
        gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(tile), image(icon, 18, NULL), TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(line), tile, FALSE, FALSE, 0);
        GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(labels), text(title, NULL), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(labels), text(kind, "fg-detail"), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
        GtkWidget *check = image("object-select-symbolic", 16, "fg-check");
        gtk_widget_set_opacity(check, on ? 1 : 0);
        gtk_box_pack_end(GTK_BOX(line), check, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), line);
        g_object_set_data_full(G_OBJECT(button), "device", g_strdup(d->name), g_free);
        g_object_set_data(G_OBJECT(button), "fg-active", GINT_TO_POINTER(on));
        g_autofree char *name = g_strdup_printf("%s, %s%s", title, kind, on ? ", in use" : "");
        atk_object_set_name(gtk_widget_get_accessible(button), name);
        g_signal_connect(button, "clicked", G_CALLBACK(device_chosen), GINT_TO_POINTER(input));
        fg_card_add(group, button);
    }
}

/* A slider between a quiet and a loud icon, without a number, as a row's control. */
static GtkWidget *slider(const char *low, const char *high, double max, double value, const char *name,
                         Apply apply, GtkWidget **range_out) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_size_request(box, 320, -1);
    GtkWidget *range = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, MAX(max, value), 1);
    gtk_scale_set_draw_value(GTK_SCALE(range), FALSE);
    gtk_range_set_value(GTK_RANGE(range), value);
    gtk_style_context_add_class(gtk_widget_get_style_context(range), "fg-slider");
    atk_object_set_name(gtk_widget_get_accessible(range), name);
    g_signal_connect(range, "value-changed", G_CALLBACK(slider_moved), apply);
    g_signal_connect(range, "destroy", G_CALLBACK(slider_gone), NULL);
    gtk_box_pack_start(GTK_BOX(box), image(low, 16, "fg-slider-icon"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), range, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), image(high, 16, "fg-slider-icon"), FALSE, FALSE, 0);
    if (range_out)
        *range_out = range;
    return box;
}

static GtkWidget *mute_check(gboolean muted, const char *operation, const char *target, const char *name) {
    GtkWidget *b = gtk_check_button_new_with_label("Mute");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), muted);
    g_object_set_data_full(G_OBJECT(b), "target", g_strdup(target), g_free);
    atk_object_set_name(gtk_widget_get_accessible(b), name);
    g_signal_connect(b, "toggled", G_CALLBACK(mute_toggled), (gpointer)operation);
    return b;
}

static Device *find(GPtrArray *devices, const char *name) {
    for (guint i = 0; name && i < devices->len; ++i)
        if (g_str_equal(((Device *)devices->pdata[i])->name, name))
            return devices->pdata[i];
    return NULL;
}

/* ---- Input level: the default input's peak while the page is open, from a short parec stream ---- */

#define METER_STEPS 16
typedef struct {
    GtkWidget *bar;
    GSubprocess *proc;
    GCancellable *cancel;
    guchar buffer[1600];
    double shown;
} Meter;
static void end_with_parent(gpointer data) {
    (void)data;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}
static void meter_stop(Meter *m) {
    g_cancellable_cancel(m->cancel);
    if (m->proc)
        g_subprocess_force_exit(m->proc);
    g_clear_object(&m->proc);
    m->bar = NULL;
}
static void meter_free(Meter *m) {
    g_object_unref(m->cancel);
    g_free(m);
}
static void meter_read(GObject *source, GAsyncResult *res, gpointer data) {
    Meter *m = data;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), res, NULL);
    if (n <= 0 || g_cancellable_is_cancelled(m->cancel)) {
        if (m->bar) /* the recorder ended: show silence */
            gtk_level_bar_set_value(GTK_LEVEL_BAR(m->bar), 0);
        meter_free(m);
        return;
    }
    int peak = 0;
    for (gssize i = 0; i + 1 < n; i += 2) {
        int v = abs((int)(gint16)(m->buffer[i] | m->buffer[i + 1] << 8));
        peak = MAX(peak, v);
    }
    /* -54 dB .. 0 dB across the bar; the shown level falls back gently. */
    double level = peak > 0 ? (20 * log10(peak / 32768.0) + 54) / 54 : 0;
    level = CLAMP(level, 0, 1);
    m->shown = MAX(level, m->shown - 0.06);
    if (m->bar)
        gtk_level_bar_set_value(GTK_LEVEL_BAR(m->bar), round(m->shown * METER_STEPS));
    g_input_stream_read_async(G_INPUT_STREAM(source), m->buffer, sizeof m->buffer, G_PRIORITY_DEFAULT,
                              m->cancel, meter_read, m);
}
static void meter_gone(GtkWidget *bar, gpointer data) {
    (void)bar;
    meter_stop(data);
}
static GtkWidget *meter_new(const char *source) {
    GtkWidget *bar = gtk_level_bar_new_for_interval(0, METER_STEPS);
    gtk_level_bar_set_mode(GTK_LEVEL_BAR(bar), GTK_LEVEL_BAR_MODE_DISCRETE);
    gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(bar), GTK_LEVEL_BAR_OFFSET_LOW);
    gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(bar), GTK_LEVEL_BAR_OFFSET_HIGH);
    gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(bar), GTK_LEVEL_BAR_OFFSET_FULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(bar), "fg-meter");
    gtk_widget_set_size_request(bar, 272, -1);
    gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(bar), "Input level");
    Meter *m = g_new0(Meter, 1);
    m->bar = bar;
    m->cancel = g_cancellable_new();
    g_autofree char *device = g_strdup_printf("--device=%s", source);
    GSubprocessLauncher *launcher =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_set_child_setup(launcher, end_with_parent, NULL, NULL);
    m->proc = g_subprocess_launcher_spawn(launcher, NULL, "parec", device, "--format=s16le", "--rate=16000",
                                          "--channels=1", "--latency-msec=40",
                                          "--client-name=Stillo Settings input level",
                                          "--stream-name=Input level", NULL);
    g_object_unref(launcher);
    if (!m->proc) {
        gtk_widget_set_sensitive(bar, FALSE);
        meter_free(m);
        return bar;
    }
    g_signal_connect(bar, "destroy", G_CALLBACK(meter_gone), m);
    g_input_stream_read_async(g_subprocess_get_stdout_pipe(m->proc), m->buffer, sizeof m->buffer,
                              G_PRIORITY_DEFAULT, m->cancel, meter_read, m);
    return bar;
}

/* ---- Apps ---- */

static char *app_icon(const Stream *s) {
    const char *names[] = {s->icon, s->id, s->binary};
    for (guint i = 0; i < G_N_ELEMENTS(names); ++i)
        if (has_icon(names[i]))
            return g_strdup(names[i]);
    const char *ids[] = {s->id, s->binary};
    for (guint i = 0; i < G_N_ELEMENTS(ids); ++i) {
        if (!ids[i])
            continue;
        g_autofree char *desktop = g_strdup_printf("%s.desktop", ids[i]);
        g_autoptr(GDesktopAppInfo) info = g_desktop_app_info_new(desktop);
        GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
        if (icon && G_IS_THEMED_ICON(icon))
            return g_strdup(g_themed_icon_get_names(G_THEMED_ICON(icon))[0]);
    }
    if (s->app) {
        g_autofree char *lower = g_ascii_strdown(s->app, -1);
        g_strdelimit(lower, " ", '-');
        if (has_icon(lower))
            return g_steal_pointer(&lower);
    }
    return g_strdup("application-x-executable");
}

static void app_rows(GtkWidget *slot, Snapshot *s) {
    GtkWidget *apps = fg_group(slot, "Applications");
    if (!s->streams->len) {
        fg_row(apps, "No apps are playing sound", "Apps appear here while they play, each with its own volume.",
               NULL);
        return;
    }
    for (guint i = 0; i < s->streams->len; ++i) {
        Stream *a = s->streams->pdata[i];
        const char *name = a->app ? a->app : "Unknown app";
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-row");
        g_autofree char *icon = app_icon(a);
        GtkWidget *glyph = image(icon, 28, "fg-app-icon");
        gtk_widget_set_valign(glyph, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(row), glyph, FALSE, FALSE, 0);
        GtkWidget *title = text(name, NULL);
        gtk_widget_set_valign(title, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(row), title, TRUE, TRUE, 0);
        if (s->sinks->len > 1 && a->sink) {
            GtkWidget *out = gtk_combo_box_text_new();
            for (guint k = 0; k < s->sinks->len; ++k) {
                Device *d = s->sinks->pdata[k];
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(out), d->name, d->description ? d->description : d->name);
            }
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(out), a->sink);
            gtk_widget_set_size_request(out, 150, -1);
            gtk_widget_set_valign(out, GTK_ALIGN_CENTER);
            g_object_set_data_full(G_OBJECT(out), "fg-current", g_strdup(a->sink), g_free);
            g_object_set_data_full(G_OBJECT(out), "stream", g_strdup(a->index), g_free);
            g_autofree char *out_name = g_strdup_printf("%s output", name);
            atk_object_set_name(gtk_widget_get_accessible(out), out_name);
            g_signal_connect(out, "changed", G_CALLBACK(stream_routed), NULL);
            gtk_box_pack_end(GTK_BOX(row), out, FALSE, FALSE, 0);
        }
        GtkWidget *mute = gtk_toggle_button_new();
        gtk_button_set_relief(GTK_BUTTON(mute), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(mute), "fg-round");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), a->muted);
        gtk_button_set_image(GTK_BUTTON(mute), gtk_image_new_from_icon_name(
            a->muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic", GTK_ICON_SIZE_BUTTON));
        g_object_set_data(G_OBJECT(mute), "fg-icon-mute", GINT_TO_POINTER(1));
        g_object_set_data_full(G_OBJECT(mute), "target", g_strdup(a->index), g_free);
        g_autofree char *mute_name = g_strdup_printf("Mute %s", name);
        atk_object_set_name(gtk_widget_get_accessible(mute), mute_name);
        gtk_widget_set_tooltip_text(mute, "Mute");
        gtk_widget_set_valign(mute, GTK_ALIGN_CENTER);
        g_signal_connect(mute, "toggled", G_CALLBACK(mute_toggled), "set-sink-input-mute");
        gtk_box_pack_end(GTK_BOX(row), mute, FALSE, FALSE, 0);
        GtkWidget *range = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, MAX(100, a->volume), 1);
        gtk_scale_set_draw_value(GTK_SCALE(range), FALSE);
        gtk_range_set_value(GTK_RANGE(range), a->volume);
        gtk_widget_set_size_request(range, 200, -1);
        gtk_widget_set_valign(range, GTK_ALIGN_CENTER);
        gtk_style_context_add_class(gtk_widget_get_style_context(range), "fg-slider");
        g_object_set_data_full(G_OBJECT(range), "stream", g_strdup(a->index), g_free);
        g_autofree char *volume_name = g_strdup_printf("%s volume", name);
        atk_object_set_name(gtk_widget_get_accessible(range), volume_name);
        g_signal_connect(range, "value-changed", G_CALLBACK(slider_moved), apply_stream);
        g_signal_connect(range, "destroy", G_CALLBACK(slider_gone), NULL);
        gtk_box_pack_end(GTK_BOX(row), range, FALSE, FALSE, 0);
        fg_card_add(apps, row);
    }
}

/* ---- Alert sounds: the freedesktop sound theme GTK apps and the desktop play their alerts from ---- */

static GSettings *sound_settings(void) {
    static GSettings *settings;
    if (settings)
        return settings;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.sound", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "event-sounds") && g_settings_schema_has_key(schema, "theme-name"))
        settings = g_settings_new_full(schema, NULL, NULL);
    return settings;
}

/* Theme directory name -> its display name, for every installed theme with an index. */
static GHashTable *sound_themes(void) {
    GHashTable *themes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(dirs, g_build_filename(g_get_user_data_dir(), "sounds", NULL));
    for (const char *const *d = g_get_system_data_dirs(); *d; ++d)
        g_ptr_array_add(dirs, g_build_filename(*d, "sounds", NULL));
    for (guint i = 0; i < dirs->len; ++i) {
        g_autoptr(GDir) dir = g_dir_open(dirs->pdata[i], 0, NULL);
        const char *entry;
        while (dir && (entry = g_dir_read_name(dir))) {
            if (g_hash_table_contains(themes, entry))
                continue;
            g_autofree char *index = g_build_filename(dirs->pdata[i], entry, "index.theme", NULL);
            g_autoptr(GKeyFile) key = g_key_file_new();
            if (!g_key_file_load_from_file(key, index, G_KEY_FILE_NONE, NULL))
                continue;
            if (g_key_file_get_boolean(key, "Sound Theme", "Hidden", NULL))
                continue;
            char *title = g_key_file_get_locale_string(key, "Sound Theme", "Name", NULL, NULL);
            g_hash_table_insert(themes, g_strdup(entry), title ? title : g_strdup(entry));
        }
    }
    g_ptr_array_unref(dirs);
    return themes;
}

/* The theme's alert sound file, falling back along Inherits= and finally to freedesktop. */
static char *alert_file(const char *theme, int depth) {
    static const char *const names[] = {"bell", "dialog-warning", "dialog-information", "message", "complete"};
    static const char *const exts[] = {".oga", ".ogg", ".wav"};
    const char *const *data = g_get_system_data_dirs();
    g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(roots, g_build_filename(g_get_user_data_dir(), "sounds", theme, NULL));
    for (; *data; ++data)
        g_ptr_array_add(roots, g_build_filename(*data, "sounds", theme, NULL));
    for (guint n = 0; n < G_N_ELEMENTS(names); ++n)
        for (guint r = 0; r < roots->len; ++r)
            for (guint e = 0; e < G_N_ELEMENTS(exts); ++e) {
                g_autofree char *file = g_strconcat(names[n], exts[e], NULL);
                char *path = g_build_filename(roots->pdata[r], "stereo", file, NULL);
                if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
                    return path;
                g_free(path);
            }
    if (depth > 4)
        return NULL;
    for (guint r = 0; r < roots->len; ++r) {
        g_autofree char *index = g_build_filename(roots->pdata[r], "index.theme", NULL);
        g_autoptr(GKeyFile) key = g_key_file_new();
        if (!g_key_file_load_from_file(key, index, G_KEY_FILE_NONE, NULL))
            continue;
        g_auto(GStrv) parents = g_key_file_get_string_list(key, "Sound Theme", "Inherits", NULL, NULL);
        for (int i = 0; parents && parents[i]; ++i) {
            char *found = alert_file(g_strstrip(parents[i]), depth + 1);
            if (found)
                return found;
        }
    }
    return g_str_equal(theme, "freedesktop") ? NULL : alert_file("freedesktop", depth + 1);
}

static void play_alert(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    GSettings *s = sound_settings();
    g_autofree char *theme = s ? g_settings_get_string(s, "theme-name") : g_strdup("freedesktop");
    g_autofree char *file = alert_file(theme, 0);
    if (!file) {
        fg_error("This sound theme has no alert sound.");
        return;
    }
    const char *argv[] = {"paplay", "--client-name=Stillo Settings", "--property=media.role=event", file, NULL};
    GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    g_clear_object(&p);
}
static void theme_chosen(GtkComboBox *box, gpointer data) {
    (void)data;
    const char *id = gtk_combo_box_get_active_id(box);
    if (id && sound_settings())
        g_settings_set_string(sound_settings(), "theme-name", id);
}
static gint by_title(gconstpointer a, gconstpointer b, gpointer themes) {
    return g_utf8_collate(g_hash_table_lookup(themes, a), g_hash_table_lookup(themes, b));
}

static void alerts(GtkWidget *slot) {
    GSettings *s = sound_settings();
    if (!s)
        return;
    GtkWidget *card = fg_group(slot, "Alerts");
    GtkWidget *effects = gtk_switch_new();
    g_settings_bind(s, "event-sounds", effects, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Play sound effects", "Alerts and sounds of the desktop and its apps.", effects);
    g_autoptr(GHashTable) themes = sound_themes();
    g_autofree char *current = g_settings_get_string(s, "theme-name");
    if (!g_hash_table_contains(themes, current))
        g_hash_table_insert(themes, g_strdup(current), g_strdup(current));
    GList *ids = g_list_sort_with_data(g_hash_table_get_keys(themes), by_title, themes);
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *box = gtk_combo_box_text_new();
    for (GList *p = ids; p; p = p->next)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), p->data, g_hash_table_lookup(themes, p->data));
    g_list_free(ids);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), current);
    atk_object_set_name(gtk_widget_get_accessible(box), "Alert sound theme");
    g_signal_connect(box, "changed", G_CALLBACK(theme_chosen), NULL);
    GtkWidget *play = gtk_button_new_from_icon_name("media-playback-start-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(play, "Play the alert sound");
    atk_object_set_name(gtk_widget_get_accessible(play), "Play the alert sound");
    g_signal_connect(play, "clicked", G_CALLBACK(play_alert), NULL);
    gtk_box_pack_start(GTK_BOX(controls), box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), play, FALSE, FALSE, 0);
    fg_row(card, "Alert sound", "The sound theme alerts are played from.", controls);
}

/* ---- Bluetooth headphone modes: high quality playback (A2DP) or headset with microphone (HFP/HSP) ---- */

typedef enum { MODE_OTHER, MODE_MUSIC, MODE_HEADSET, MODE_OFF } Mode;
static Mode profile_mode(const char *id) {
    if (g_str_equal(id, "off"))
        return MODE_OFF;
    if (g_str_has_prefix(id, "a2dp") || g_str_has_prefix(id, "bap-sink"))
        return MODE_MUSIC;
    if (strstr(id, "headset") || strstr(id, "hfp") || strstr(id, "hsp") || g_str_has_prefix(id, "bap-duplex"))
        return MODE_HEADSET;
    return MODE_OTHER;
}
/* "High Fidelity Playback (A2DP Sink, codec AAC)" -> "AAC". */
static char *profile_codec(const char *label) {
    const char *c = label ? strstr(label, "codec ") : NULL;
    if (!c)
        return NULL;
    c += 6;
    size_t n = strcspn(c, ",)");
    return n ? g_strndup(c, n) : NULL;
}
static gboolean is_bluetooth(const Card *c) {
    return g_strcmp0(c->bus, "bluetooth") == 0 || (c->name && g_str_has_prefix(c->name, "bluez_card."));
}
/* The profile to switch to for a mode: the plain one (the server picks the codec) if offered, else the first. */
static const char *mode_profile(const Card *c, Mode mode) {
    const char *first = NULL;
    for (guint i = 0; i < c->profiles->len; ++i) {
        const char *id = c->profiles->pdata[i];
        if (profile_mode(id) != mode)
            continue;
        if (g_str_equal(id, "a2dp-sink") || g_str_equal(id, "headset-head-unit"))
            return id;
        if (!first)
            first = id;
    }
    return first;
}
/* A headset that came back with only its headset profile (after the sound service restarted, or when
 * it connected while busy elsewhere) offers high quality again once BlueZ reconnects it. */
static void reconnected(GObject *source, GAsyncResult *res, gpointer data) {
    (void)data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &error);
    if (error) {
        g_dbus_error_strip_remote_error(error);
        g_autofree char *message = g_strdup_printf("The headphones did not reconnect: %s", error->message);
        fg_error(message);
    }
    fg_refresh_later();
}
static void disconnected(GObject *source, GAsyncResult *res, gpointer path) {
    g_autoptr(GVariant) r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    g_dbus_connection_call(G_DBUS_CONNECTION(source), "org.bluez", path, "org.bluez.Device1", "Connect", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 30000, NULL, reconnected, NULL);
    g_free(path);
}
static void reconnect(const char *path) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus || !path) {
        fg_error("Bluetooth is unavailable, so the headphones cannot be reconnected.");
        g_clear_object(&bus);
        return;
    }
    g_dbus_connection_call(bus, "org.bluez", path, "org.bluez.Device1", "Disconnect", NULL, NULL,
                           G_DBUS_CALL_FLAGS_NONE, 15000, NULL, disconnected, g_strdup(path));
    g_object_unref(bus);
}
static void mode_chosen(GtkButton *button, gpointer data) {
    (void)data;
    if (g_object_get_data(G_OBJECT(button), "fg-active"))
        return;
    if (!g_object_get_data(G_OBJECT(button), "profile")) {
        gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
        reconnect(g_object_get_data(G_OBJECT(button), "bluez-path"));
        return;
    }
    audio_set(TRUE, "set-card-profile", g_object_get_data(G_OBJECT(button), "card"),
              g_object_get_data(G_OBJECT(button), "profile"), NULL);
}

/* Saved in WirePlumber's own state, so it holds for every session and takes effect at once. */
static void autoswitch_toggled(GtkSwitch *toggle, GParamSpec *spec, gpointer data) {
    (void)spec;
    (void)data;
    const char *argv[] = {"wpctl", "settings", "--save", "bluetooth.autoswitch-to-headset-profile",
                          gtk_switch_get_active(toggle) ? "true" : "false", NULL};
    GError *err = NULL;
    GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &err);
    if (!p) {
        fg_error(err->message);
        g_clear_error(&err);
        fg_refresh_later();
        return;
    }
    g_subprocess_communicate_utf8_async(p, NULL, NULL, audio_done, GINT_TO_POINTER(TRUE));
    g_object_unref(p);
}

static void bluetooth_modes(GtkWidget *slot, Snapshot *s) {
    gboolean autoswitch_shown = FALSE;
    static const struct {
        Mode mode;
        const char *icon, *title, *detail;
    } modes[] = {
        {MODE_MUSIC, "audio-headphones-symbolic", "High quality",
         "Best sound for music and video. The microphone is off."},
        {MODE_HEADSET, "audio-headset-symbolic", "Headset",
         "Turns on the microphone for calls. Sound quality is lower."},
    };
    for (guint i = 0; i < s->cards->len; ++i) {
        Card *c = s->cards->pdata[i];
        /* Shown whenever the headset offers either mode, so a lost mode can be brought back from here. */
        if (!c->name || !is_bluetooth(c) || (!mode_profile(c, MODE_MUSIC) && !mode_profile(c, MODE_HEADSET)))
            continue;
        const char *device = c->description ? c->description : "Bluetooth headphones";
        Mode active = c->active ? profile_mode(c->active) : MODE_OTHER;
        g_autofree char *heading = g_strdup_printf("%s mode", device);
        GtkWidget *group = fg_group(slot, heading);
        for (guint m = 0; m < G_N_ELEMENTS(modes); ++m) {
            gboolean on = active == modes[m].mode;
            const char *profile = mode_profile(c, modes[m].mode);
            const char *detail = profile ? modes[m].detail
                                         : "Not offered right now. Click to reconnect the headphones and get it back.";
            GtkWidget *tile = fg_tile(modes[m].icon, on ? "active" : NULL);
            GtkWidget *check = image(profile ? "object-select-symbolic" : "view-refresh-symbolic", 16,
                                     profile ? "fg-check" : "fg-slider-icon");
            gtk_widget_set_opacity(check, on || !profile ? 1 : 0);
            GtkWidget *button = fg_icon_row(group, tile, modes[m].title, detail, check, TRUE);
            g_object_set_data_full(G_OBJECT(button), "bluez-path", g_strdup(c->path), g_free);
            g_autofree char *spoken = g_strdup_printf("%s, %s%s", modes[m].title, device, on ? ", in use" : "");
            atk_object_set_name(gtk_widget_get_accessible(button), spoken);
            g_object_set_data_full(G_OBJECT(button), "card", g_strdup(c->name), g_free);
            g_object_set_data_full(G_OBJECT(button), "profile", g_strdup(profile), g_free);
            g_object_set_data(G_OBJECT(button), "fg-active", GINT_TO_POINTER(on));
            g_signal_connect(button, "clicked", G_CALLBACK(mode_chosen), NULL);
        }
        /* One switch for all headphones: WirePlumber's setting is global. Off stops apps that open the
           headphones' microphone from dropping the sound to headset quality for a moment. */
        if (s->autoswitch >= 0 && !autoswitch_shown) {
            autoswitch_shown = TRUE;
            GtkWidget *toggle = gtk_switch_new();
            gtk_switch_set_active(GTK_SWITCH(toggle), s->autoswitch == 1);
            atk_object_set_name(gtk_widget_get_accessible(toggle), "Switch to Headset when an app uses the microphone");
            g_signal_connect(toggle, "notify::active", G_CALLBACK(autoswitch_toggled), NULL);
            fg_row(group, "Switch to Headset when an app uses the microphone",
                   "Off keeps high quality sound. For calls on these headphones, choose Headset above.", toggle);
        }
        /* Several codecs for the mode in use (SBC, AAC, LDAC...): offer them, with Automatic first. */
        if (active != MODE_MUSIC && active != MODE_HEADSET)
            continue;
        GtkWidget *codecs = gtk_combo_box_text_new();
        guint count = 0;
        for (guint k = 0; k < c->profiles->len; ++k) {
            const char *id = c->profiles->pdata[k];
            if (profile_mode(id) != active)
                continue;
            g_autofree char *codec = profile_codec(c->labels->pdata[k]);
            gboolean plain = g_str_equal(id, "a2dp-sink") || g_str_equal(id, "headset-head-unit");
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(codecs), id,
                                      plain ? "Automatic" : codec ? codec : (const char *)c->labels->pdata[k]);
            ++count;
        }
        if (count < 2) {
            gtk_widget_destroy(codecs);
            continue;
        }
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(codecs), c->active);
        g_object_set_data_full(G_OBJECT(codecs), "fg-current", g_strdup(c->active), g_free);
        g_object_set_data_full(G_OBJECT(codecs), "card", g_strdup(c->name), g_free);
        g_signal_connect(codecs, "changed", G_CALLBACK(profile_chosen), NULL);
        fg_row(group, "Codec", "How sound is compressed on the way to the headphones.", codecs);
    }
}

/* ---- Advanced: sound card profiles ---- */

static gboolean advanced_open; /* stays open across refreshes while Settings runs */
static void advanced_toggled(GtkExpander *expander, GParamSpec *spec, gpointer data) {
    (void)spec;
    (void)data;
    advanced_open = gtk_expander_get_expanded(expander);
}
static void advanced(GtkWidget *slot, Snapshot *s) {
    guint usable = 0;
    for (guint i = 0; i < s->cards->len; ++i)
        usable += ((Card *)s->cards->pdata[i])->name && ((Card *)s->cards->pdata[i])->profiles->len;
    if (!usable)
        return;
    GtkWidget *expander = gtk_expander_new("Advanced");
    gtk_style_context_add_class(gtk_widget_get_style_context(expander), "fg-advanced");
    gtk_expander_set_expanded(GTK_EXPANDER(expander), advanced_open);
    g_signal_connect(expander, "notify::expanded", G_CALLBACK(advanced_toggled), NULL);
    GtkWidget *inside = gtk_box_new(GTK_ORIENTATION_VERTICAL, 19);
    gtk_widget_set_margin_top(inside, 10);
    gtk_container_add(GTK_CONTAINER(expander), inside);
    gtk_box_pack_start(GTK_BOX(slot), expander, FALSE, FALSE, 0);
    GtkWidget *cards = fg_group(inside, "Sound card profiles");
    for (guint i = 0; i < s->cards->len; ++i) {
        Card *c = s->cards->pdata[i];
        if (!c->name || !c->profiles->len)
            continue;
        GtkWidget *box = gtk_combo_box_text_new();
        for (guint k = 0; k < c->profiles->len; ++k)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), c->profiles->pdata[k], c->labels->pdata[k]);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(box), c->active);
        gtk_widget_set_size_request(box, 220, -1);
        g_object_set_data_full(G_OBJECT(box), "fg-current", g_strdup(c->active), g_free);
        g_object_set_data_full(G_OBJECT(box), "card", g_strdup(c->name), g_free);
        g_signal_connect(box, "changed", G_CALLBACK(profile_chosen), NULL);
        fg_row(cards, c->description ? c->description : c->name, "How the card's outputs and inputs are used.", box);
    }
}

/* ---- Following changes made elsewhere (the mixer, a plugged headset) ---- */

static GSubprocess *events;
static GDataInputStream *event_lines;
static void audio_event(GObject *source, GAsyncResult *res, gpointer data) {
    (void)data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(source), res, NULL, NULL);
    if (!line || fg_settings_page != SOUND) {
        if (events)
            g_subprocess_force_exit(events);
        g_clear_object(&events);
        g_clear_object(&event_lines);
        return;
    }
    /* Defaults changed, or an output, input or app stream came or went. Every pactl and parec run is
     * a client of its own, so client and recording events are ignored to avoid refreshing in a loop. */
    gboolean device = strstr(line, " on sink #") || strstr(line, " on source #") ||
                      strstr(line, " on sink-input #") || strstr(line, " on card #");
    if (strstr(line, "'change' on server") || strstr(line, "'change' on card #") ||
        (device && (strstr(line, "'new'") || strstr(line, "'remove'"))))
        fg_refresh_later();
    g_data_input_stream_read_line_async(event_lines, G_PRIORITY_DEFAULT, NULL, audio_event, NULL);
}
static void follow_audio(void) {
    if (events)
        return;
    GSubprocessLauncher *launcher =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_set_child_setup(launcher, end_with_parent, NULL, NULL);
    events = g_subprocess_launcher_spawn(launcher, NULL, "pactl", "subscribe", NULL);
    g_object_unref(launcher);
    if (!events)
        return;
    event_lines = g_data_input_stream_new(g_subprocess_get_stdout_pipe(events));
    g_data_input_stream_read_line_async(event_lines, G_PRIORITY_DEFAULT, NULL, audio_event, NULL);
}

/* ---- The page ---- */

static void build(GtkWidget *slot, Snapshot *s) {
    if (!s->sink) {
        fg_row(fg_group(slot, "Output"), "No audio server available",
               "Sound settings appear when PipeWire or PulseAudio is running.", NULL);
        return;
    }
    follow_audio();

    Device *out = find(s->sinks, s->sink);
    GtkWidget *card = fg_group(slot, "Output");
    if (out) {
        int volume = out->channels > 1 ? MAX(out->volumes[0], out->volumes[1]) : out->volumes[0];
        GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
        gtk_box_pack_start(GTK_BOX(controls), slider("audio-volume-low-symbolic", "audio-volume-high-symbolic", 100,
                                                     volume, "Output volume", apply_output, &output.volume),
                           TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(controls), mute_check(out->muted, "set-sink-mute", "@DEFAULT_SINK@", "Mute output"),
                           FALSE, FALSE, 0);
        fg_row(card, "Output volume", NULL, controls);
        g_signal_connect(output.volume, "destroy", G_CALLBACK(output_gone), NULL);
        output.stereo = out->channels == 2 && g_strcmp0(out->map, "front-left,front-right") == 0;
        output.balance = NULL;
        if (output.stereo) {
            int l = out->volumes[0], r = out->volumes[1];
            double b = l >= r ? (l ? -(1.0 - (double)r / l) : 0) : 1.0 - (double)l / r;
            GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_widget_set_size_request(line, 320, -1);
            GtkWidget *range = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, -100, 100, 1);
            gtk_scale_set_draw_value(GTK_SCALE(range), FALSE);
            gtk_scale_add_mark(GTK_SCALE(range), 0, GTK_POS_BOTTOM, NULL);
            gtk_range_set_value(GTK_RANGE(range), b * 100);
            gtk_style_context_add_class(gtk_widget_get_style_context(range), "fg-slider");
            gtk_style_context_add_class(gtk_widget_get_style_context(range), "fg-balance");
            atk_object_set_name(gtk_widget_get_accessible(range), "Balance");
            g_signal_connect(range, "value-changed", G_CALLBACK(slider_moved), apply_output);
            g_signal_connect(range, "destroy", G_CALLBACK(slider_gone), NULL);
            gtk_box_pack_start(GTK_BOX(line), text("Left", "fg-detail"), FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(line), range, TRUE, TRUE, 0);
            gtk_box_pack_start(GTK_BOX(line), text("Right", "fg-detail"), FALSE, FALSE, 0);
            /* Lines the balance slider up with the volume slider above it. */
            GtkWidget *pad = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
            gtk_box_pack_start(GTK_BOX(pad), line, TRUE, TRUE, 0);
            GtkWidget *spacer = gtk_check_button_new_with_label("Mute");
            gtk_widget_set_opacity(spacer, 0);
            gtk_widget_set_sensitive(spacer, FALSE);
            gtk_widget_set_can_focus(spacer, FALSE);
            gtk_box_pack_start(GTK_BOX(pad), spacer, FALSE, FALSE, 0);
            fg_row(card, "Balance", NULL, pad);
            output.balance = range;
        }
    }
    GtkWidget *outs = fg_group(slot, "Play sound through");
    if (s->sinks->len)
        device_rows(outs, s->sinks, s->sink, FALSE);
    else
        fg_row(outs, "No outputs detected", NULL, NULL);

    bluetooth_modes(slot, s);

    Device *in = find(s->sources, s->source);
    GtkWidget *input = fg_group(slot, "Input");
    if (in) {
        int volume = in->channels > 1 ? MAX(in->volumes[0], in->volumes[1]) : in->volumes[0];
        GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
        gtk_box_pack_start(GTK_BOX(controls),
                           slider("microphone-sensitivity-low-symbolic", "microphone-sensitivity-high-symbolic", 100,
                                  volume, "Input volume", apply_input, NULL),
                           TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(controls), mute_check(in->muted, "set-source-mute", "@DEFAULT_SOURCE@", "Mute input"),
                           FALSE, FALSE, 0);
        fg_row(input, "Input volume", NULL, controls);
        GtkWidget *level = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
        /* Recording from a Bluetooth headset makes WirePlumber switch it to headset mode, which lowers
         * the sound quality for everything; its level is not measured here for that reason. */
        gboolean bluetooth_in = g_str_has_prefix(in->name, "bluez_") || g_strcmp0(in->bus, "bluetooth") == 0;
        GtkWidget *bar = bluetooth_in ? text("Not measured for Bluetooth microphones", "fg-detail") : meter_new(in->name);
        GtkWidget *holder = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_size_request(holder, 320, -1);
        gtk_box_set_center_widget(GTK_BOX(holder), bar);
        gtk_box_pack_start(GTK_BOX(level), holder, TRUE, TRUE, 0);
        GtkWidget *spacer = gtk_check_button_new_with_label("Mute");
        gtk_widget_set_opacity(spacer, 0);
        gtk_widget_set_sensitive(spacer, FALSE);
        gtk_widget_set_can_focus(spacer, FALSE);
        gtk_box_pack_start(GTK_BOX(level), spacer, FALSE, FALSE, 0);
        fg_row(input, "Input level", NULL, level);
    } else {
        fg_row(input, "No microphones detected", "Connect a microphone or headset to record sound.", NULL);
    }
    if (s->sources->len) {
        GtkWidget *ins = fg_group(slot, "Record from");
        device_rows(ins, s->sources, s->source, TRUE);
    }

    app_rows(slot, s);
    alerts(slot);
    advanced(slot, s);
}

static void loaded(GObject *source, GAsyncResult *res, gpointer user) {
    (void)source;
    GWeakRef *ref = user;
    GtkWidget *slot = g_weak_ref_get(ref);
    g_weak_ref_clear(ref);
    g_free(ref);
    Snapshot *s = g_task_propagate_pointer(G_TASK(res), NULL);
    if (!slot) {
        if (s)
            snapshot_free(s);
        return;
    }
    g_object_set_data_full(G_OBJECT(slot), "snapshot", s, snapshot_free);
    GList *children = gtk_container_get_children(GTK_CONTAINER(slot));
    for (GList *p = children; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(children);
    build(slot, s);
    gtk_widget_show_all(slot);
    g_object_unref(slot);
}

void fg_sound_page(GtkWidget *body) {
    GtkWidget *slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 19);
    gtk_box_pack_start(GTK_BOX(body), slot, FALSE, FALSE, 0);
    GtkWidget *loading = gtk_spinner_new();
    gtk_spinner_start(GTK_SPINNER(loading));
    gtk_box_pack_start(GTK_BOX(slot), loading, FALSE, FALSE, 0);
    GWeakRef *ref = g_new(GWeakRef, 1);
    g_weak_ref_init(ref, slot);
    GTask *task = g_task_new(NULL, NULL, loaded, ref);
    g_task_run_in_thread(task, collect);
    g_object_unref(task);
}
