/* Clipboard guard: removes hidden characters (clip-clean.c) from text as soon as it is copied, so every paste
 * gets the clean text. It watches the clipboard through ext-data-control on Wayland (Xwayland apps included,
 * wlroots mirrors their CLIPBOARD) and through GtkClipboard owner changes on Xorg. Only when cleaning changes
 * something does the shell take the clipboard over, offering the cleaned plain text and, when the app offered
 * it, cleaned HTML; other copies are never touched. Images, files, office objects and password-manager
 * secrets are left alone without being read. A small notice says what was removed and can put the original
 * back once. The middle-click selection is not touched: owning it would clear the highlight in the source app. */
#define _GNU_SOURCE
#include "clip-clean.h"
#include "shell.h"

#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <gtk-layer-shell.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

#include "ext-data-control-v1-client-protocol.h"

#define MAX_TEXT (4 * 1024 * 1024)
#define READ_TIMEOUT_MS 3000
#define NOTICE_SECONDS 6

static GSettings *prefs;
static gboolean running;
static guint generation;          /* bumps with every clipboard change; a slow read of an older copy is dropped */
static char *original, *original_html; /* the text as copied, for "Use Original" */
static void (*offer)(const char *text, const char *html);

static void notice_show(const char *summary);
static void notice_restored(void);
static void flat_shape(GtkWidget *w, GtkAllocation *box, gpointer data);

/* ---- What a copy offers ---- */

typedef struct {
    gboolean utf8, plain, html, leave;
} Mimes;

static void note_mime(Mimes *m, const char *mime) {
    if (!g_ascii_strcasecmp(mime, "text/plain;charset=utf-8") || g_str_equal(mime, "UTF8_STRING")) m->utf8 = TRUE;
    else if (g_str_equal(mime, "text/plain") || g_str_equal(mime, "TEXT") || g_str_equal(mime, "STRING")) m->plain = TRUE;
    else if (g_str_equal(mime, "text/html")) m->html = TRUE;
    /* Leave a copy alone when it carries more than text that a clean copy could not replace. */
    static const char *const keep[] = {"image/", "audio/", "video/", "font/", "model/", "text/uri-list",
                                       "x-special/", "application/x-kde-", "x-kde-passwordManagerHint",
                                       "application/vnd.portal.", "application/x-openoffice", "application/vnd.oasis",
                                       "application/x-qt-image", "application/x-color"};
    for (gsize i = 0; i < G_N_ELEMENTS(keep); i++)
        if (g_str_has_prefix(mime, keep[i])) m->leave = TRUE;
}

/* text/html as UTF-8: Firefox on Xorg sends UTF-16 with a byte order mark. */
static char *html_utf8(const char *data, gsize len) {
    if (len >= 2 && (guchar)data[0] == 0xFF && (guchar)data[1] == 0xFE)
        return g_convert(data + 2, len - 2, "UTF-8", "UTF-16LE", NULL, NULL, NULL);
    if (len >= 2 && (guchar)data[0] == 0xFE && (guchar)data[1] == 0xFF)
        return g_convert(data + 2, len - 2, "UTF-8", "UTF-16BE", NULL, NULL, NULL);
    while (len && data[len - 1] == '\0') len--;
    if (!g_utf8_validate(data, (gssize)len, NULL)) return NULL;
    return g_strndup(data, len);
}

static void options(FgCleanOptions *o) {
    o->spaces = g_settings_get_boolean(prefs, "clipboard-clean-spaces");
    o->nbsp = g_settings_get_boolean(prefs, "clipboard-clean-nbsp");
    o->keep_rtl = g_settings_get_boolean(prefs, "clipboard-clean-keep-rtl");
    o->lookalikes = g_settings_get_boolean(prefs, "clipboard-clean-lookalikes");
}

/* Both reads of one copy are in: clean them, and take the clipboard over when anything changed. */
static void copied(guint gen, const char *text, const char *html) {
    if (gen != generation || !running || !text || !*text) return;
    FgCleanOptions o;
    options(&o);
    FgCleanReport report = {0}, markup = {0};
    g_autofree char *clean = fg_clip_clean(text, -1, &o, &report);
    g_autofree char *clean_html = html ? fg_clip_clean(html, -1, &o, &markup) : NULL;
    if (!clean && !clean_html) return;
    g_free(original);
    g_free(original_html);
    original = g_strdup(text);
    original_html = g_strdup(html);
    offer(clean ? clean : text, clean_html ? clean_html : html);
    /* The log names counts only: clipboard contents stay private. */
    g_message("Clipboard: cleaned %u hidden or unusual characters", fg_clip_clean_total(&report));
    if (clean && g_settings_get_boolean(prefs, "clipboard-clean-notice")) {
        g_autofree char *summary = fg_clip_clean_summary(&report);
        notice_show(summary);
    }
}

/* One copy being read: the plain text and, when offered, the HTML. */
typedef struct {
    guint gen, pending;
    char *text, *html;
} Copy;

static Copy *copy_new(guint gen) {
    Copy *c = g_new0(Copy, 1);
    c->gen = gen;
    return c;
}

static void copy_part_done(Copy *c) {
    if (--c->pending) return;
    copied(c->gen, c->text, c->html);
    g_free(c->text);
    g_free(c->html);
    g_free(c);
}

static void use_original(void) {
    if (!original || !offer) return;
    offer(original, original_html);
    g_clear_pointer(&original, g_free);
    g_clear_pointer(&original_html, g_free);
    notice_restored();
}

/* ---- Wayland: ext-data-control ---- */

static struct ext_data_control_manager_v1 *manager;
static struct ext_data_control_device_v1 *device;
static struct ext_data_control_source_v1 *source; /* ours, while it holds the clipboard */
static struct wl_seat *seat;

typedef struct {
    char *text, *html;
} Served;

static void offer_mime(void *data, struct ext_data_control_offer_v1 *o, const char *mime) {
    (void)o;
    note_mime(data, mime);
}

static const struct ext_data_control_offer_v1_listener offer_listener = {offer_mime};

static void device_offer(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)data; (void)dev;
    ext_data_control_offer_v1_add_listener(o, &offer_listener, g_new0(Mimes, 1));
}

static void offer_free(struct ext_data_control_offer_v1 *o) {
    g_free(wl_proxy_get_user_data((struct wl_proxy *)o));
    ext_data_control_offer_v1_destroy(o);
}

typedef struct {
    Copy *copy;
    gboolean html;
    GByteArray *bytes;
    GCancellable *cancel;
    guint timeout;
} Read;

static gboolean read_timeout(gpointer data) {
    Read *r = data;
    r->timeout = 0;
    g_cancellable_cancel(r->cancel);
    return G_SOURCE_REMOVE;
}

static void read_chunk(GObject *stream, GAsyncResult *result, gpointer data) {
    Read *r = data;
    GBytes *chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(stream), result, NULL);
    gsize n = chunk ? g_bytes_get_size(chunk) : 0;
    gboolean failed = !chunk || r->bytes->len + n > MAX_TEXT;
    if (n && !failed) {
        g_byte_array_append(r->bytes, g_bytes_get_data(chunk, NULL), n);
        g_bytes_unref(chunk);
        g_input_stream_read_bytes_async(G_INPUT_STREAM(stream), 65536, G_PRIORITY_DEFAULT, r->cancel, read_chunk, r);
        return;
    }
    if (chunk) g_bytes_unref(chunk);
    if (!failed) {
        const char *data_ = (const char *)r->bytes->data;
        gsize len = r->bytes->len;
        if (r->html) r->copy->html = html_utf8(data_, len);
        else {
            while (len && data_[len - 1] == '\0') len--;
            if (g_utf8_validate(data_, (gssize)len, NULL)) r->copy->text = g_strndup(data_, len);
        }
    }
    if (r->timeout) g_source_remove(r->timeout);
    g_object_unref(r->cancel);
    g_byte_array_unref(r->bytes);
    g_object_unref(stream);
    copy_part_done(r->copy);
    g_free(r);
}

static void receive(struct ext_data_control_offer_v1 *o, const char *mime, Copy *copy, gboolean html) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return;
    ext_data_control_offer_v1_receive(o, mime, fds[1]);
    close(fds[1]);
    Read *r = g_new0(Read, 1);
    r->copy = copy;
    r->html = html;
    r->bytes = g_byte_array_new();
    r->cancel = g_cancellable_new();
    r->timeout = g_timeout_add(READ_TIMEOUT_MS, read_timeout, r);
    copy->pending++;
    GInputStream *in = g_unix_input_stream_new(fds[0], TRUE);
    g_input_stream_read_bytes_async(in, 65536, G_PRIORITY_DEFAULT, r->cancel, read_chunk, r);
}

static void device_selection(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)data; (void)dev;
    generation++;
    if (!o) return;
    Mimes *m = wl_proxy_get_user_data((struct wl_proxy *)o);
    /* A source of ours that is still alive is the clipboard we just set: another copy cancels it first. */
    if (!source && running && !m->leave && (m->utf8 || m->plain)) {
        Copy *copy = copy_new(generation);
        copy->pending = 1; /* held until both reads are started */
        receive(o, m->utf8 ? "text/plain;charset=utf-8" : "text/plain", copy, FALSE);
        if (m->html) receive(o, "text/html", copy, TRUE);
        wl_display_flush(gdk_wayland_display_get_wl_display(gdk_display_get_default()));
        copy_part_done(copy);
    }
    offer_free(o);
}

static void device_primary(void *data, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)data; (void)dev;
    if (o) offer_free(o);
}

static void device_finished(void *data, struct ext_data_control_device_v1 *dev) {
    (void)data;
    ext_data_control_device_v1_destroy(dev);
    if (device == dev) device = NULL;
}

static const struct ext_data_control_device_v1_listener device_listener = {device_offer, device_selection,
                                                                           device_finished, device_primary};

static void written(GObject *stream, GAsyncResult *result, gpointer data) {
    g_output_stream_write_all_finish(G_OUTPUT_STREAM(stream), result, NULL, NULL);
    g_bytes_unref(data);
    g_object_unref(stream);
}

static void source_send(void *data, struct ext_data_control_source_v1 *src, const char *mime, int32_t fd) {
    (void)src;
    Served *s = data;
    const char *what = g_str_equal(mime, "text/html") && s->html ? s->html : s->text;
    GBytes *bytes = g_bytes_new(what, strlen(what));
    GOutputStream *out = g_unix_output_stream_new(fd, TRUE);
    gsize len;
    const void *buf = g_bytes_get_data(bytes, &len);
    /* Asynchronous: the reader may be this shell itself, on the same main loop. */
    g_output_stream_write_all_async(out, buf, len, G_PRIORITY_DEFAULT, NULL, written, bytes);
}

static void served_free(Served *s) {
    g_free(s->text);
    g_free(s->html);
    g_free(s);
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *src) {
    served_free(data);
    ext_data_control_source_v1_destroy(src);
    if (source == src) source = NULL;
}

static const struct ext_data_control_source_v1_listener source_listener = {source_send, source_cancelled};

static void wayland_offer(const char *text, const char *html) {
    if (!manager || !device) return;
    struct ext_data_control_source_v1 *src = ext_data_control_manager_v1_create_data_source(manager);
    const char *mimes[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"};
    for (guint i = 0; i < G_N_ELEMENTS(mimes); i++) ext_data_control_source_v1_offer(src, mimes[i]);
    if (html) ext_data_control_source_v1_offer(src, "text/html");
    Served *s = g_new0(Served, 1);
    s->text = g_strdup(text);
    s->html = g_strdup(html);
    ext_data_control_source_v1_add_listener(src, &source_listener, s);
    ext_data_control_device_v1_set_selection(device, src);
    source = src;
}

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *iface, uint32_t version) {
    (void)data; (void)version;
    if (g_str_equal(iface, ext_data_control_manager_v1_interface.name))
        manager = wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1);
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

static gboolean wayland_start(GdkDisplay *display) {
    if (!manager) {
        struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
        struct wl_registry *registry = wl_display_get_registry(wl);
        wl_registry_add_listener(registry, &registry_listener, NULL);
        wl_display_roundtrip(wl);
        GdkSeat *gseat = gdk_display_get_default_seat(display);
        seat = gseat ? gdk_wayland_seat_get_wl_seat(gseat) : NULL;
    }
    if (!manager || !seat) {
        g_message("Clipboard guard: the compositor offers no ext-data-control; copied text is not cleaned");
        return FALSE;
    }
    if (!device) {
        device = ext_data_control_manager_v1_get_data_device(manager, seat);
        ext_data_control_device_v1_add_listener(device, &device_listener, NULL);
    }
    return TRUE;
}

static void wayland_stop(void) {
    if (device) ext_data_control_device_v1_destroy(device);
    device = NULL; /* a source of ours keeps serving until the next copy replaces it */
}

/* ---- Xorg: GtkClipboard ---- */

static GtkClipboard *clipboard;
static GObject *owner;
static gulong owner_handler;
static char *x_text, *x_html; /* what we serve while we own CLIPBOARD */

static void x_got_text(GtkClipboard *cb, const char *text, gpointer data) {
    (void)cb;
    Copy *c = data;
    c->text = g_strdup(text);
    copy_part_done(c);
}

static void x_got_html(GtkClipboard *cb, GtkSelectionData *sel, gpointer data) {
    (void)cb;
    Copy *c = data;
    gint len = sel ? gtk_selection_data_get_length(sel) : -1;
    if (len > 0 && len <= MAX_TEXT) c->html = html_utf8((const char *)gtk_selection_data_get_data(sel), (gsize)len);
    /* One request at a time: GTK's X11 transfers of one clipboard do not overlap reliably. */
    gtk_clipboard_request_text(cb, x_got_text, c);
}

static void x_targets(GtkClipboard *cb, GdkAtom *atoms, gint n, gpointer data) {
    guint gen = GPOINTER_TO_UINT(data);
    if (gen != generation || !atoms) return;
    Mimes m = {0};
    for (gint i = 0; i < n; i++) {
        g_autofree char *name = gdk_atom_name(atoms[i]);
        note_mime(&m, name);
    }
    if (m.leave || !(m.utf8 || m.plain)) return;
    Copy *copy = copy_new(gen);
    copy->pending = 1;
    if (m.html) gtk_clipboard_request_contents(cb, gdk_atom_intern_static_string("text/html"), x_got_html, copy);
    else gtk_clipboard_request_text(cb, x_got_text, copy);
}

static void x_owner_change(GtkClipboard *cb, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    generation++;
    if (!running || gtk_clipboard_get_owner(cb) == owner) return;
    gtk_clipboard_request_targets(cb, x_targets, GUINT_TO_POINTER(generation));
}

static void x_get(GtkClipboard *cb, GtkSelectionData *sel, guint info, gpointer data) {
    (void)cb; (void)data;
    if (info == 1 && x_html) gtk_selection_data_set(sel, gdk_atom_intern_static_string("text/html"), 8,
                                                    (const guchar *)x_html, (gint)strlen(x_html));
    else if (x_text) gtk_selection_data_set_text(sel, x_text, -1);
}

static void x_clear(GtkClipboard *cb, gpointer data) {
    (void)cb; (void)data;
}

static void x_offer(const char *text, const char *html) {
    g_free(x_text);
    g_free(x_html);
    x_text = g_strdup(text);
    x_html = g_strdup(html);
    GtkTargetList *list = gtk_target_list_new(NULL, 0);
    gtk_target_list_add_text_targets(list, 0);
    if (html) gtk_target_list_add(list, gdk_atom_intern_static_string("text/html"), 0, 1);
    gint n;
    GtkTargetEntry *targets = gtk_target_table_new_from_list(list, &n);
    gtk_clipboard_set_with_owner(clipboard, targets, (guint)n, x_get, x_clear, owner);
    gtk_target_table_free(targets, n);
    gtk_target_list_unref(list);
}

/* ---- The notice ---- */

static GtkWidget *notice, *notice_title, *notice_detail, *notice_button;
static guint notice_timer, fade_timer;
static double fade;
static gboolean hovered;

static void notice_close_now(void) {
    if (notice_timer) g_source_remove(notice_timer);
    if (fade_timer) g_source_remove(fade_timer);
    notice_timer = fade_timer = 0;
    g_clear_pointer(&notice, gtk_widget_destroy);
}

static gboolean animations(void) {
    gboolean on = TRUE;
    g_object_get(gtk_settings_get_default(), "gtk-enable-animations", &on, NULL);
    return on;
}

static gboolean fade_step(gpointer data) {
    double step = GPOINTER_TO_INT(data) > 0 ? 0.12 : -0.10;
    fade = CLAMP(fade + step, 0, 1);
    if (notice) gtk_widget_set_opacity(notice, fade);
    if (fade <= 0) {
        fade_timer = 0;
        notice_close_now();
        return G_SOURCE_REMOVE;
    }
    if (fade >= 1) {
        fade_timer = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void notice_hide(void) {
    if (!notice) return;
    if (fade_timer) g_source_remove(fade_timer);
    fade_timer = 0;
    if (!animations()) {
        notice_close_now();
        return;
    }
    fade_timer = g_timeout_add(16, fade_step, GINT_TO_POINTER(-1));
}

static gboolean notice_expired(gpointer data) {
    (void)data;
    notice_timer = 0;
    if (!hovered) notice_hide();
    return G_SOURCE_REMOVE;
}

static void notice_arm(guint seconds) {
    if (notice_timer) g_source_remove(notice_timer);
    notice_timer = g_timeout_add_seconds(seconds, notice_expired, NULL);
}

static gboolean notice_crossing(GtkWidget *w, GdkEventCrossing *e, gpointer data) {
    (void)w; (void)data;
    if (e->detail == GDK_NOTIFY_INFERIOR) return FALSE;
    hovered = e->type == GDK_ENTER_NOTIFY;
    if (!hovered && !notice_timer) notice_arm(2);
    return FALSE;
}

static gboolean notice_pressed(GtkWidget *w, GdkEventButton *e, gpointer data) {
    (void)w; (void)e; (void)data;
    notice_hide();
    return TRUE;
}

static void restore_clicked(GtkButton *b, gpointer data) {
    (void)b; (void)data;
    use_original();
}

static void style(GtkWidget *w, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(w), name);
}

static const char notice_css[] =
    ".fg-clip-notice {background:alpha(@stillo_bg,0.94);color:@stillo_ink;border:1px solid alpha(@stillo_ink,0.10);"
    "border-radius:14px;padding:8px 8px 8px 10px;box-shadow:0 8px 24px rgba(0,0,0,0.22),0 1px 3px rgba(0,0,0,0.12);}"
    ".fg-light .fg-clip-notice {background:alpha(@stillo_bg,0.96);border-color:alpha(black,0.08);"
    "box-shadow:0 8px 24px rgba(0,0,0,0.12),0 1px 3px rgba(0,0,0,0.08);}"
    ".fg-clip-flat .fg-clip-notice {box-shadow:none;}"
    "window.fg-clip-flat {background:@stillo_bg;}"
    ".fg-clip-flat .fg-clip-notice {border-radius:14px;}"
    ".fg-clip-tile {background:@stillo_accent;color:@stillo_on_accent;border-radius:8px;min-width:28px;min-height:28px;}"
    ".fg-clip-title {font-size:13px;font-weight:600;}"
    ".fg-clip-detail {font-size:12px;color:@stillo_muted;}"
    ".fg-surface .fg-clip-notice button.fg-clip-restore {background:alpha(@stillo_ink,0.08);border-radius:8px;"
    "padding:4px 10px;font-size:12px;font-weight:500;}"
    ".fg-surface .fg-clip-notice button.fg-clip-restore:hover {background:alpha(@stillo_ink,0.14);}"
    ".fg-surface .fg-clip-notice button.fg-clip-restore:active {background:alpha(@stillo_ink,0.20);}";

static void notice_build(void) {
    GdkDisplay *display = gdk_display_get_default();
    GdkScreen *screen = gdk_display_get_default_screen(display);
    gboolean x11 = GDK_IS_X11_DISPLAY(display);
    gboolean flat = x11 && !gdk_screen_is_composited(screen);
    notice = gtk_window_new(x11 ? GTK_WINDOW_POPUP : GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(notice), "Stillo Clipboard");
    GdkVisual *rgba = gdk_screen_get_rgba_visual(screen);
    if (rgba && !flat) gtk_widget_set_visual(notice, rgba);
    gtk_widget_set_app_paintable(notice, !flat);
    gtk_window_set_decorated(GTK_WINDOW(notice), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(notice), TRUE);
    gtk_window_set_accept_focus(GTK_WINDOW(notice), FALSE);
    style(notice, "fg-surface");
    if (flat) {
        style(notice, "fg-clip-flat");
        g_signal_connect(notice, "size-allocate", G_CALLBACK(flat_shape), NULL);
    }
    if (fg_shell_light()) style(notice, "fg-light");
    if (!x11) {
        gtk_layer_init_for_window(GTK_WINDOW(notice));
        gtk_layer_set_namespace(GTK_WINDOW(notice), "stillo-clipboard");
        gtk_layer_set_layer(GTK_WINDOW(notice), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(notice), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_layer_set_anchor(GTK_WINDOW(notice), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_margin(GTK_WINDOW(notice), GTK_LAYER_SHELL_EDGE_TOP, 0); /* under the bar's zone */
    }
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    style(box, "fg-clip-notice");
    int shadow = flat ? 0 : 14;
    g_object_set(box, "margin", shadow, NULL);
    gtk_widget_set_margin_top(box, flat ? 0 : 8);
    GtkWidget *tile = gtk_image_new_from_icon_name("edit-paste-symbolic", GTK_ICON_SIZE_MENU);
    style(tile, "fg-clip-tile");
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(box), tile, FALSE, FALSE, 0);
    GtkWidget *words = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_valign(words, GTK_ALIGN_CENTER);
    notice_title = gtk_label_new(NULL);
    style(notice_title, "fg-clip-title");
    gtk_label_set_xalign(GTK_LABEL(notice_title), 0);
    notice_detail = gtk_label_new(NULL);
    style(notice_detail, "fg-clip-detail");
    gtk_label_set_xalign(GTK_LABEL(notice_detail), 0);
    gtk_label_set_line_wrap(GTK_LABEL(notice_detail), TRUE);
    gtk_label_set_width_chars(GTK_LABEL(notice_detail), 34);
    gtk_label_set_max_width_chars(GTK_LABEL(notice_detail), 48);
    gtk_box_pack_start(GTK_BOX(words), notice_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(words), notice_detail, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), words, TRUE, TRUE, 0);
    notice_button = gtk_button_new_with_label("Use Original");
    style(notice_button, "fg-clip-restore");
    gtk_widget_set_valign(notice_button, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(notice_button, "Put the text back as it was copied, hidden characters included");
    g_signal_connect(notice_button, "clicked", G_CALLBACK(restore_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(box), notice_button, FALSE, FALSE, 0);
    GtkWidget *events = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(events), FALSE);
    gtk_widget_add_events(events, GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK | GDK_BUTTON_PRESS_MASK);
    g_signal_connect(events, "enter-notify-event", G_CALLBACK(notice_crossing), NULL);
    g_signal_connect(events, "leave-notify-event", G_CALLBACK(notice_crossing), NULL);
    g_signal_connect(events, "button-press-event", G_CALLBACK(notice_pressed), NULL);
    gtk_container_add(GTK_CONTAINER(events), box);
    gtk_container_add(GTK_CONTAINER(notice), events);
    g_signal_connect(notice, "destroy", G_CALLBACK(gtk_widget_destroyed), &notice);
}

/* Xorg without a compositor has no transparency: round the window itself with a shape. */
static void flat_shape(GtkWidget *w, GtkAllocation *box, gpointer data) {
    (void)data;
    GdkWindow *win = gtk_widget_get_window(w);
    if (!win) return;
    int r = 14, width = box->width, height = box->height;
    cairo_region_t *region = cairo_region_create();
    for (int y = 0; y < height; y++) {
        int dy = y < r ? r - y : y >= height - r ? y - (height - r - 1) : 0;
        int inset = dy ? r - (int)(sqrt((double)r * r - (double)dy * dy) + 0.5) : 0;
        cairo_rectangle_int_t row = {inset, y, width - 2 * inset, 1};
        cairo_region_union_rectangle(region, &row);
    }
    gdk_window_shape_combine_region(win, region, 0, 0);
    cairo_region_destroy(region);
}

/* Xorg: centred under the bar of the display with the pointer. */
static void notice_place(void) {
    GdkDisplay *display = gdk_display_get_default();
    if (!GDK_IS_X11_DISPLAY(display)) return;
    GdkSeat *seat_ = gdk_display_get_default_seat(display);
    int px = 0, py = 0;
    if (seat_) gdk_device_get_position(gdk_seat_get_pointer(seat_), NULL, &px, &py);
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(display, px, py);
    if (!monitor) monitor = gdk_display_get_primary_monitor(display);
    if (!monitor) return;
    GdkRectangle area;
    gdk_monitor_get_workarea(monitor, &area);
    int w;
    gtk_widget_get_preferred_width(notice, NULL, &w);
    gboolean flat = !gdk_screen_is_composited(gdk_display_get_default_screen(display));
    gtk_window_move(GTK_WINDOW(notice), area.x + (area.width - w) / 2, area.y + (flat ? 8 : 0));
}

static void notice_present(const char *title, const char *detail, gboolean restorable, guint seconds) {
    gboolean fresh = !notice;
    if (fade_timer) {
        g_source_remove(fade_timer);
        fade_timer = 0;
    }
    if (fresh) notice_build();
    gtk_label_set_text(GTK_LABEL(notice_title), title);
    gtk_label_set_text(GTK_LABEL(notice_detail), detail);
    gtk_widget_set_visible(notice_detail, detail && *detail);
    gtk_widget_set_no_show_all(notice_button, !restorable);
    gtk_widget_set_visible(notice_button, restorable);
    atk_object_set_name(gtk_widget_get_accessible(notice), title);
    if (fresh) {
        gtk_widget_show_all(notice);
        gtk_widget_set_visible(notice_button, restorable);
        gtk_widget_set_visible(notice_detail, detail && *detail);
    }
    gtk_window_resize(GTK_WINDOW(notice), 1, 1);
    notice_place();
    hovered = FALSE;
    if (fresh && animations()) {
        fade = 0;
        gtk_widget_set_opacity(notice, 0);
        fade_timer = g_timeout_add(16, fade_step, GINT_TO_POINTER(1));
    } else {
        fade = 1;
        gtk_widget_set_opacity(notice, 1);
    }
    notice_arm(seconds);
}

static void notice_show(const char *summary) {
    notice_present("Clipboard cleaned", summary, TRUE, NOTICE_SECONDS);
}

static void notice_restored(void) {
    if (!notice) return; /* restored without the notice open: nothing to update */
    notice_present("Original text is on the clipboard", "Hidden characters included, until your next copy.", FALSE, 3);
}

/* ---- On and off ---- */

static void update(void) {
    gboolean want = g_settings_get_boolean(prefs, "clipboard-clean");
    if (want == running) return;
    GdkDisplay *display = gdk_display_get_default();
    if (want) {
        if (GDK_IS_WAYLAND_DISPLAY(display)) {
            if (!wayland_start(display)) return;
            offer = wayland_offer;
        } else {
            if (!clipboard) {
                clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
                owner = g_object_new(G_TYPE_OBJECT, NULL);
            }
            if (!gdk_display_request_selection_notification(display, GDK_SELECTION_CLIPBOARD))
                g_message("Clipboard guard: the X server cannot report clipboard changes (no XFixes)");
            owner_handler = g_signal_connect(clipboard, "owner-change", G_CALLBACK(x_owner_change), NULL);
            offer = x_offer;
        }
        running = TRUE;
    } else {
        running = FALSE;
        generation++;
        if (GDK_IS_WAYLAND_DISPLAY(display)) wayland_stop();
        else if (owner_handler) {
            g_signal_handler_disconnect(clipboard, owner_handler);
            owner_handler = 0;
        }
        notice_close_now();
    }
}

static void changed(GSettings *settings, const char *key, gpointer data) {
    (void)settings; (void)key; (void)data;
    update();
}

void fg_clipboard_guard_init(void) {
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    gboolean usable = schema && g_settings_schema_has_key(schema, "clipboard-clean-lookalikes");
    if (schema) g_settings_schema_unref(schema);
    if (!usable) return;
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, notice_css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    prefs = g_settings_new("org.stillo.desktop");
    g_signal_connect(prefs, "changed::clipboard-clean", G_CALLBACK(changed), NULL);
    update();
}
