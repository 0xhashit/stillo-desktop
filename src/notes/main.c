/* Stillo Notes: the app, its look and the command line.
 *
 *   stillo-notes                  open the notes window
 *   stillo-notes --notion-sign-in  sign in to Notion (Settings > Notes runs it); --notion-sign-out, --sync-now
 *   stillo-notes --transcribe     transcribe a call (the call app's sound and your microphone) into a note
 *   stillo-notes --quick          a small Quick Note window (the Super+N shortcut and the desktop widget use it)
 *   stillo-notes --new TEXT       save TEXT as a new note without opening anything
 *   stillo-notes --open ID        open a note
 *   stillo-notes --search WORDS   open the window searching for WORDS
 *
 * One instance per session: starting it again hands the request to the running app. */
#include "notes.h"
#include "../core/palette.h"
#include <glib-unix.h>
#include <locale.h>

GSettings *notes_prefs;
static GSettings *interface_prefs;
static GtkCssProvider *provider;

static GSettings *optional_settings(const char *id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    return schema ? g_settings_new(id) : NULL;
}

gboolean notes_dark(void) {
    if (!interface_prefs) return TRUE;
    g_autofree char *scheme = g_settings_get_string(interface_prefs, "color-scheme");
    return !g_str_equal(scheme, "prefer-light"); /* as the other Stillo apps: dark unless light is asked for */
}

void notes_accent(GdkRGBA *color) {
    gdk_rgba_parse(color, fg_palette_color(fg_palette_current(interface_prefs), notes_dark(), FG_TONE_ACCENT));
}

gboolean notes_animations(void) {
    return !interface_prefs || g_settings_get_boolean(interface_prefs, "enable-animations");
}

/* Stillo's colours are written out, so Notes looks the same under any GTK theme: neutral greys, one blue. */
static const char css[] =
"@define-color nt_on_accent %s;\n"
"@define-color nt_bg %s;\n@define-color nt_side %s;\n@define-color nt_view %s;\n@define-color nt_ink %s;\n"
"@define-color nt_muted %s;\n@define-color nt_accent %s;\n@define-color nt_raised %s;\n"
"window.stillo-notes { background-color: @nt_view; color: @nt_ink; }\n"
"window.stillo-notes headerbar.nt-bar { min-height: 46px; padding: 0 8px; background: @nt_bg; box-shadow: none;\n"
"  border-bottom: 1px solid alpha(@nt_ink, 0.09); }\n"
"window.stillo-notes headerbar.nt-bar:backdrop { background: @nt_bg; }\n"
"window.stillo-notes .nt-tool, window.stillo-notes menubutton.nt-tool > button {\n"
"  min-width: 32px; min-height: 30px; padding: 0 4px; border: none; border-radius: 8px; background: none;\n"
"  box-shadow: none; color: alpha(@nt_ink, 0.78); transition: background-color 140ms ease-out, color 140ms ease-out; }\n"
"window.stillo-notes .nt-tool:hover, window.stillo-notes menubutton.nt-tool > button:hover {\n"
"  background-color: alpha(@nt_ink, 0.08); color: @nt_ink; }\n"
"window.stillo-notes .nt-tool:checked, window.stillo-notes menubutton.nt-tool > button:checked {\n"
"  background-color: alpha(@nt_ink, 0.12); color: @nt_ink; }\n"
"window.stillo-notes .nt-tool:disabled { color: alpha(@nt_ink, 0.25); }\n"
"window.stillo-notes .nt-tool.recording { background-color: @nt_accent; color: @nt_on_accent; }\n"
"window.stillo-notes .nt-tool.recording:hover { background-color: shade(@nt_accent, 1.08); }\n"
"window.stillo-notes entry.nt-search { min-height: 30px; min-width: 200px; border-radius: 9px; border: 1px solid transparent;\n"
"  background-color: alpha(@nt_ink, 0.07); box-shadow: none; color: @nt_ink; }\n"
"window.stillo-notes entry.nt-search:focus { border-color: alpha(@nt_accent, 0.75); box-shadow: 0 0 0 3px alpha(@nt_accent, 0.25);\n"
"  background-color: @nt_view; }\n"
/* sidebar */
"window.stillo-notes .nt-sidebar { background-color: @nt_side; }\n"
"window.stillo-notes .nt-sidebar list { background: none; }\n"
"window.stillo-notes .nt-sidebar list row { margin: 1px 8px; padding: 6px 8px; border-radius: 8px; background: none;\n"
"  color: @nt_ink; transition: background-color 120ms ease-out; }\n"
"window.stillo-notes .nt-sidebar list row:hover { background-color: alpha(@nt_ink, 0.05); }\n"
"window.stillo-notes .nt-sidebar list row:selected { background-color: alpha(@nt_ink, 0.11); color: @nt_ink; }\n"
"window.stillo-notes .nt-sidebar list row:selected image { color: @nt_accent; }\n"
"window.stillo-notes .nt-sidebar image { color: @nt_accent; }\n"
"window.stillo-notes .nt-sidebar .nt-count { color: @nt_muted; font-size: 0.9em; font-feature-settings: \"tnum\"; }\n"
"window.stillo-notes .nt-sidebar .nt-heading { color: @nt_muted; font-size: 0.8em; font-weight: 700; margin: 14px 18px 4px; }\n"
"window.stillo-notes .nt-sidebar button.nt-add { margin: 8px; padding: 4px 10px; border: none; border-radius: 8px;\n"
"  background: none; box-shadow: none; color: @nt_muted; }\n"
"window.stillo-notes .nt-sidebar button.nt-add:hover { background-color: alpha(@nt_ink, 0.06); color: @nt_ink; }\n"
"window.stillo-notes .nt-sidebar list row.nt-side-head, window.stillo-notes .nt-sidebar list row.nt-side-head:hover {\n"
"  background: none; margin-top: 14px; padding-bottom: 2px; }\n"
"window.stillo-notes .nt-sidebar .nt-side-head label { color: @nt_muted; font-size: 0.8em; font-weight: 700; }\n"
"window.stillo-notes .nt-sidebar button.nt-sync { margin: 0 8px; padding: 4px 10px; border: none; border-radius: 8px;\n"
"  background: none; box-shadow: none; }\n"
"window.stillo-notes .nt-sidebar button.nt-sync label { color: @nt_muted; font-size: 0.86em; }\n"
"window.stillo-notes .nt-sidebar button.nt-sync:hover { background-color: alpha(@nt_ink, 0.06); }\n"
"window.stillo-notes .nt-sidebar button.nt-sync.nt-sync-problem label { color: @nt_accent; }\n"
/* Notion pages */
"window.stillo-notes .nt-notion-bar { padding: 8px 14px; background-color: @nt_view; border-bottom: 1px solid alpha(@nt_ink, 0.06); }\n"
"window.stillo-notes button.nt-pill { min-height: 26px; padding: 0 12px; border: none; border-radius: 999px; box-shadow: none;\n"
"  background-color: alpha(@nt_ink, 0.07); color: @nt_ink; }\n"
"window.stillo-notes button.nt-pill label { color: @nt_ink; }\n"
"window.stillo-notes button.nt-pill:hover { background-color: alpha(@nt_ink, 0.12); }\n"
"window.stillo-notes button.nt-pill-accent { background-color: @nt_accent; }\n"
"window.stillo-notes button.nt-pill-accent label { color: @nt_on_accent; }\n"
"window.stillo-notes button.nt-pill-accent:hover { background-color: shade(@nt_accent, 1.08); }\n"
/* note list */
"window.stillo-notes .nt-list, window.stillo-notes .nt-list list { background-color: @nt_bg; }\n"
"window.stillo-notes .nt-list list row { margin: 0 8px; padding: 9px 12px; border-radius: 9px; background: none; color: @nt_ink;\n"
"  transition: background-color 120ms ease-out; }\n"
"window.stillo-notes .nt-list list row:hover { background-color: alpha(@nt_ink, 0.04); }\n"
"window.stillo-notes .nt-list list row:selected { background-color: alpha(@nt_accent, %s); color: @nt_ink; }\n"
"window.stillo-notes .nt-list list row:selected:backdrop { background-color: alpha(@nt_ink, 0.10); }\n"
"window.stillo-notes .nt-list .nt-title { font-weight: 600; }\n"
"window.stillo-notes .nt-list .nt-date { color: @nt_ink; font-size: 0.88em; font-feature-settings: \"tnum\"; }\n"
"window.stillo-notes .nt-list .nt-snippet, window.stillo-notes .nt-list .nt-folder { color: @nt_muted; font-size: 0.88em; }\n"
"window.stillo-notes .nt-list .nt-pin { color: @nt_accent; }\n"
"window.stillo-notes .nt-section { color: @nt_ink; font-weight: 700; font-size: 0.86em; margin: 14px 20px 4px; }\n"
"window.stillo-notes .nt-separator { margin: 0 20px; min-height: 1px; background-color: alpha(@nt_ink, 0.07); }\n"
"window.stillo-notes .nt-empty { color: @nt_muted; font-size: 1.05em; }\n"
"window.stillo-notes .nt-empty-big { color: alpha(@nt_ink, 0.35); font-size: 1.25em; font-weight: 600; }\n"
/* editor */
"window.stillo-notes textview.notes-editor, window.stillo-notes textview.notes-editor text { background-color: @nt_view; color: @nt_ink; }\n"
"window.stillo-notes textview.notes-editor text selection { background-color: alpha(@nt_accent, 0.32); color: @nt_ink; }\n"
"window.stillo-notes textview.notes-editor { caret-color: @nt_accent; }\n"
/* the toast */
"window.stillo-notes .nt-toast { padding: 6px 8px 6px 14px; border-radius: 999px; background-color: @nt_raised; color: @nt_ink;\n"
"  box-shadow: 0 6px 22px alpha(black, 0.22), 0 0 0 1px alpha(@nt_ink, 0.08); margin-bottom: 18px; }\n"
"window.stillo-notes .nt-toast label { font-size: 0.94em; }\n"
"window.stillo-notes .nt-toast button { min-height: 24px; padding: 0 10px; border: none; border-radius: 999px; background: none;\n"
"  box-shadow: none; color: @nt_accent; font-weight: 600; }\n"
"window.stillo-notes .nt-toast button:hover { background-color: alpha(@nt_accent, 0.12); }\n"
"window.stillo-notes .nt-toast .nt-live { color: @nt_accent; }\n"
/* popovers */
"popover.nt-popover { padding: 6px; background-color: @nt_raised; color: @nt_ink; border: 1px solid alpha(@nt_ink, 0.10);\n"
"  border-radius: 12px; box-shadow: 0 8px 28px alpha(black, 0.25); }\n"
"popover.nt-popover label, popover.nt-popover image { color: @nt_ink; }\n"
"popover.nt-popover separator { margin: 4px 6px; background-color: alpha(@nt_ink, 0.10); }\n"
"popover.nt-popover entry { background-color: @nt_view; color: @nt_ink; border: 1px solid alpha(@nt_ink, 0.15); border-radius: 8px; }\n"
"popover.nt-popover entry:focus { border-color: @nt_accent; box-shadow: 0 0 0 3px alpha(@nt_accent, 0.25); }\n"
"popover.nt-popover button.suggested-action { background: @nt_accent; color: @nt_on_accent; border: none; border-radius: 8px; }\n"
"popover.nt-popover button.suggested-action label { color: @nt_on_accent; }\n"
"window.stillo-notes paned > separator { min-width: 1px; background: alpha(@nt_ink, 0.08); background-image: none; }\n"
"popover.nt-popover button.nt-style { padding: 5px 12px; border: none; border-radius: 7px; background: none; box-shadow: none; }\n"
"popover.nt-popover button.nt-style:hover { background-color: alpha(@nt_ink, 0.08); }\n"
"popover.nt-popover .nt-style-title { font-weight: 700; font-size: 1.25em; }\n"
"popover.nt-popover .nt-style-heading { font-weight: 700; font-size: 1.1em; }\n"
"popover.nt-popover .nt-style-subheading { font-weight: 600; }\n"
"popover.nt-popover button.nt-chip { min-width: 34px; min-height: 30px; padding: 0; border: none; border-radius: 8px;\n"
"  background-color: alpha(@nt_ink, 0.06); box-shadow: none; }\n"
"popover.nt-popover button.nt-chip:hover { background-color: alpha(@nt_ink, 0.12); }\n"
"popover.nt-popover .nt-menu-hint { color: @nt_muted; font-size: 0.86em; }\n"
/* call transcription */
"window.stillo-notes.nt-call .nt-rec-dot { min-width: 10px; min-height: 10px; border-radius: 999px; background-color: alpha(@nt_ink, 0.3); }\n"
"window.stillo-notes.nt-call .nt-rec-dot.live { background-color: #ff453a; }\n"
"@keyframes nt-pulse { 0%% { opacity: 1; } 50%% { opacity: 0.35; } 100%% { opacity: 1; } }\n"
"window.stillo-notes.nt-call .nt-rec-dot.live.pulse { animation: nt-pulse 1.6s ease-in-out infinite; }\n"
"window.stillo-notes.nt-call .nt-rec-time { font-weight: 600; font-feature-settings: \"tnum\"; }\n"
"window.stillo-notes button.nt-pill.nt-pill-stop, window.stillo-notes button.nt-pill.nt-pill-stop:backdrop { background-color: #ff453a; background-image: none; }\n"
"window.stillo-notes button.nt-pill.nt-pill-stop label, window.stillo-notes button.nt-pill.nt-pill-stop:backdrop label { color: white; }\n"
"window.stillo-notes button.nt-pill.nt-pill-stop:disabled { opacity: 0.5; }\n"
"window.stillo-notes button.nt-pill.nt-pill-stop:hover { background-color: shade(#ff453a, 1.08); }\n"
"window.stillo-notes.nt-call .nt-call-source { color: @nt_muted; font-size: 0.88em; margin: 10px 16px 2px; }\n"
"window.stillo-notes.nt-call textview.nt-call-view, window.stillo-notes.nt-call textview.nt-call-view text { background-color: @nt_view; color: @nt_ink; }\n"
"window.stillo-notes.nt-call .nt-call-partial { color: @nt_muted; font-style: italic; margin: 4px 16px; min-height: 18px; }\n"
"window.stillo-notes.nt-call .nt-call-hint { color: @nt_muted; font-size: 0.82em; margin: 6px 16px 12px; }\n"
"window.stillo-notes.nt-call { background-color: @nt_view; }\n"
"window.stillo-notes.nt-call .nt-chips { margin: 6px 16px 0; }\n"
"window.stillo-notes.nt-call .nt-chips flowboxchild { padding: 0; }\n"
"window.stillo-notes button.nt-chip { border-radius: 999px; padding: 2px 10px; min-height: 22px; font-size: 0.88em; border: 1px dashed alpha(@nt_ink, 0.28); background: transparent; box-shadow: none; }\n"
"window.stillo-notes button.nt-chip.named { border: 1px solid transparent; background-color: alpha(@nt_accent, 0.16); }\n"
"window.stillo-notes button.nt-chip.named label { color: @nt_accent; font-weight: 600; }\n"
"window.stillo-notes button.nt-chip:hover { background-color: alpha(@nt_ink, 0.08); }\n"
"popover.nt-name-popover .nt-name-title { font-weight: 600; }\n"
/* quick note */
"window.stillo-notes.nt-quick headerbar.nt-bar { min-height: 40px; }\n"
"window.stillo-notes.nt-quick .nt-saved { color: @nt_muted; font-size: 0.86em; }\n";

static void load_style(void) {
    gboolean dark = notes_dark();
    const FgPalette *p = fg_palette_current(interface_prefs);
    g_autofree char *text = g_strdup_printf(css, fg_palette_color(p, dark, FG_TONE_ON_ACCENT),
        fg_palette_or(p, dark, FG_TONE_BACKGROUND, dark ? "#1e1e20" : "#f5f5f7"), fg_palette_or(p, dark, FG_TONE_SURFACE, dark ? "#252527" : "#ececee"), fg_palette_or(p, dark, FG_TONE_VIEW, dark ? "#1b1b1d" : "#ffffff"),
        fg_palette_or(p, dark, FG_TONE_INK, dark ? "#f2f2f7" : "#1d1d1f"), fg_palette_or(p, dark, FG_TONE_MUTED, dark ? "#98989f" : "#6e6e73"), fg_palette_or(p, dark, FG_TONE_ACCENT, dark ? "#0a84ff" : "#007aff"),
        p != &fg_palettes[0] && dark ? "mix(@nt_side, @nt_ink, 0.07)" : dark ? "#3a3a3d" : "#ffffff", dark ? "0.30" : "0.16");
    g_autoptr(GError) error = NULL;
    if (!gtk_css_provider_load_from_data(provider, text, -1, &error)) g_warning("Notes style: %s", error->message);
    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", dark, NULL);
}

static void interface_changed(GSettings *s, const char *key, gpointer unused) {
    (void)s; (void)unused;
    if (g_str_equal(key, "color-scheme") || g_str_equal(key, "gtk-theme")) load_style();
}

/* ---------------------------------------------------------------- dates */

char *notes_format_date(gint64 when, gboolean long_form) {
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(when);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    if (long_form) return g_date_time_format(t, "%e %B %Y, %H:%M");
    int days = g_date_time_get_day_of_year(now) - g_date_time_get_day_of_year(t);
    gboolean same_year = g_date_time_get_year(now) == g_date_time_get_year(t);
    if (same_year && days == 0) return g_date_time_format(t, "%H:%M");
    if (same_year && days == 1) return g_strdup("Yesterday");
    if (same_year && days > 1 && days < 7) return g_date_time_format(t, "%A");
    return g_date_time_format(t, "%d/%m/%Y");
}

/* ---------------------------------------------------------------- the toast */

typedef struct {
    GtkWidget *revealer, *spinner, *dot, *label, *button;
    guint timeout;
    gulong clicked;
} Toast;

static void toast_free(gpointer data) {
    Toast *t = data;
    if (t->timeout) g_source_remove(t->timeout);
    g_free(t);
}

GtkWidget *toast_new(void) {
    Toast *t = g_new0(Toast, 1);
    t->revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(t->revealer), notes_animations() ? GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP
                                                                                  : GTK_REVEALER_TRANSITION_TYPE_NONE);
    gtk_revealer_set_transition_duration(GTK_REVEALER(t->revealer), 180);
    gtk_widget_set_halign(t->revealer, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(t->revealer, GTK_ALIGN_END);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "nt-toast");
    t->spinner = gtk_spinner_new();
    t->dot = gtk_image_new_from_icon_name("media-record-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(t->dot), "nt-live");
    t->label = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(t->label), PANGO_ELLIPSIZE_START);
    gtk_label_set_max_width_chars(GTK_LABEL(t->label), 60);
    t->button = gtk_button_new_with_label("");
    gtk_box_pack_start(GTK_BOX(box), t->spinner, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), t->dot, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), t->label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), t->button, FALSE, FALSE, 0);
    gtk_widget_show_all(box);
    gtk_container_add(GTK_CONTAINER(t->revealer), box);
    g_object_set_data_full(G_OBJECT(t->revealer), "toast", t, toast_free);
    return t->revealer;
}

static gboolean toast_timeout(gpointer data) {
    Toast *t = g_object_get_data(data, "toast");
    t->timeout = 0;
    gtk_revealer_set_reveal_child(GTK_REVEALER(t->revealer), FALSE);
    return G_SOURCE_REMOVE;
}

static void toast_present(GtkWidget *toast, const char *text, gboolean busy, gboolean live, const char *button,
                          GCallback clicked, gpointer data) {
    Toast *t = g_object_get_data(G_OBJECT(toast), "toast");
    gtk_label_set_text(GTK_LABEL(t->label), text);
    gtk_widget_set_visible(t->dot, live);
    if (live) busy = FALSE;
    gtk_widget_set_visible(t->spinner, busy);
    if (busy) gtk_spinner_start(GTK_SPINNER(t->spinner));
    else gtk_spinner_stop(GTK_SPINNER(t->spinner));
    if (t->clicked) g_signal_handler_disconnect(t->button, t->clicked);
    t->clicked = 0;
    gtk_widget_set_visible(t->button, button != NULL);
    if (button) {
        gtk_button_set_label(GTK_BUTTON(t->button), button);
        t->clicked = g_signal_connect(t->button, "clicked", clicked, data);
    }
    if (t->timeout) g_source_remove(t->timeout);
    t->timeout = 0;
    /* Busy toasts stay until replaced; others fade out by themselves. */
    if (!busy && !live) t->timeout = g_timeout_add(button ? 5000 : 2600, toast_timeout, toast);
    gtk_revealer_set_reveal_child(GTK_REVEALER(toast), TRUE);
}

void toast_show(GtkWidget *toast, const char *text, gboolean busy, const char *button, GCallback clicked, gpointer data) {
    toast_present(toast, text, busy, FALSE, button, clicked, data);
}

/* A toast that stays while something is live, such as the microphone, with a blue dot instead of a spinner. */
void toast_show_live(GtkWidget *toast, const char *text, const char *button, GCallback clicked, gpointer data) {
    toast_present(toast, text, FALSE, TRUE, button, clicked, data);
}

void toast_hide(GtkWidget *toast) {
    Toast *t = g_object_get_data(G_OBJECT(toast), "toast");
    if (t->timeout) g_source_remove(t->timeout);
    t->timeout = 0;
    gtk_revealer_set_reveal_child(GTK_REVEALER(toast), FALSE);
}

/* ---------------------------------------------------------------- the desktop integration */

/* The Notes plugin gives the desktop widget, overview search and the Quick Note shortcut (Super+N). It is turned
 * on once, the first time Notes runs inside Stillo; afterwards Settings > Notes or Settings > Plugins decide. */
static void plugin_enabled(GObject *source, GAsyncResult *result, gpointer unused) {
    (void)unused;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply && notes_prefs) g_settings_set_boolean(notes_prefs, "desktop-integration-offered", TRUE);
}

static void offer_desktop_integration(GApplication *app) {
    if (!notes_prefs || g_settings_get_boolean(notes_prefs, "desktop-integration-offered")) return;
    GDBusConnection *bus = g_application_get_dbus_connection(app);
    if (!bus) return;
    g_dbus_connection_call(bus, "org.stillo.Plugins", "/org/stillo/Plugins", "org.stillo.Plugins1", "SetEnabled",
                           g_variant_new("(sb)", "org.stillo.NotesDesktop", TRUE), NULL,
                           G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, plugin_enabled, NULL);
}

/* ---------------------------------------------------------------- the app */

GtkWidget *notes_window_main(GtkApplication *app) {
    for (GList *l = gtk_application_get_windows(app); l; l = l->next)
        if (g_object_get_data(l->data, "notes-main")) return l->data;
    return notes_window_new(app);
}

static void signed_in(gboolean ok, const char *error, gpointer data) {
    GApplicationCommandLine *cmd = data;
    if (ok) {
        g_application_command_line_print(cmd, "Signed in to Notion.\n");
        sync_now();
    } else {
        g_application_command_line_printerr(cmd, "%s\n", error);
        g_application_command_line_set_exit_status(cmd, 1);
    }
    g_application_release(g_application_get_default());
    g_object_unref(cmd);
}

static void model_progress(double fraction, gboolean done, const char *error, gpointer data) {
    GApplicationCommandLine *cmd = data;
    if (!done) {
        g_application_command_line_print(cmd, "progress %.3f\n", fraction);
        return;
    }
    if (fraction >= 1) {
        if (notes_prefs) g_settings_set_string(notes_prefs, "whisper-model", g_object_get_data(G_OBJECT(cmd), "model"));
        g_application_command_line_print(cmd, "progress 1\n");
    } else {
        g_application_command_line_printerr(cmd, "%s\n", error ? error : "The model could not be downloaded.");
        g_application_command_line_set_exit_status(cmd, 1);
    }
    g_application_release(g_application_get_default());
    g_object_unref(cmd);
}

/* --sync-now keeps the app running until that pass is over, even with no window open. */
static gboolean sync_held;
static void sync_hold_check(gpointer data) {
    (void)data;
    if (sync_held && sync_state(NULL, NULL) != SYNC_BUSY) {
        sync_held = FALSE;
        sync_unlisten(&sync_held);
        g_application_release(g_application_get_default());
    }
}

static int command_line(GApplication *app, GApplicationCommandLine *cmd, gpointer unused) {
    (void)unused;
    GVariantDict *o = g_application_command_line_get_options_dict(cmd);
    gboolean sign_in = FALSE, sign_out = FALSE, sync = FALSE, transcribe = FALSE;
    const char *get_model = NULL;
    g_variant_dict_lookup(o, "whisper-model", "&s", &get_model);
    if (get_model) {
        /* Settings > Notes runs this: download a Whisper model, printing "progress 0.42" lines, then choose it */
        g_application_hold(app);
        g_object_set_data(G_OBJECT(cmd), "model", (gpointer)g_intern_string(get_model));
        whisper_fetch(get_model, model_progress, g_object_ref(cmd));
        return 0;
    }
    g_variant_dict_lookup(o, "transcribe", "b", &transcribe);
    if (transcribe) {
        transcribe_start(GTK_APPLICATION(app));
        return 0;
    }
    g_variant_dict_lookup(o, "notion-sign-in", "b", &sign_in);
    g_variant_dict_lookup(o, "notion-sign-out", "b", &sign_out);
    g_variant_dict_lookup(o, "sync-now", "b", &sync);
    if (sign_in) {
        /* Settings > Notes runs this and waits: the answer comes when the browser step is done. */
        g_application_hold(app);
        notion_sign_in(signed_in, g_object_ref(cmd));
        return 0;
    }
    if (sign_out) {
        notion_sign_out();
        return 0;
    }
    if (sync) {
        sync_now();
        if (!sync_held && sync_state(NULL, NULL) == SYNC_BUSY) {
            sync_held = TRUE;
            g_application_hold(app);
            sync_listen(G_CALLBACK(sync_hold_check), &sync_held);
        }
        return 0;
    }
    const char *text = NULL, *open = NULL, *search = NULL;
    gboolean quick = FALSE, new_note = FALSE, todo = FALSE;
    g_variant_dict_lookup(o, "todo", "b", &todo);
    g_variant_dict_lookup(o, "quick", "b", &quick);
    g_variant_dict_lookup(o, "new", "&s", &text);
    g_variant_dict_lookup(o, "open", "&s", &open);
    g_variant_dict_lookup(o, "search", "&s", &search);
    g_variant_dict_lookup(o, "new-note", "b", &new_note);
    if (text) {
        g_autofree char *folder = notes_prefs ? g_settings_get_string(notes_prefs, "quick-folder") : g_strdup("");
        Note *n = store_new(folder, text);
        g_application_command_line_print(cmd, "%s\n", n->id);
        return 0;
    }
    if (quick) {
        gtk_window_present(GTK_WINDOW(todo ? quick_todo_new(GTK_APPLICATION(app)) : quick_note_new(GTK_APPLICATION(app), NULL)));
        return 0;
    }
    GtkWidget *w = notes_window_main(GTK_APPLICATION(app));
    if (open) notes_window_open_note(w, open);
    if (search) notes_window_search(w, search);
    if (todo) notes_window_new_todo(w);
    else if (new_note) notes_window_new_note(w);
    gtk_window_present(GTK_WINDOW(w));
    return 0;
}

static void quit_action(GSimpleAction *a, GVariant *p, gpointer app) {
    (void)a; (void)p;
    for (GList *l = gtk_application_get_windows(app); l; l = gtk_application_get_windows(app))
        gtk_widget_destroy(l->data);
}

static void sort_checked_changed(GSettings *s, const char *key, gpointer unused) {
    (void)unused;
    editor_set_sort_checked(g_settings_get_boolean(s, key));
}

static void startup(GApplication *app, gpointer unused) {
    (void)unused;
    notes_prefs = optional_settings("org.stillo.notes");
    if (notes_prefs) {
        editor_set_sort_checked(g_settings_get_boolean(notes_prefs, "sort-checked"));
        g_signal_connect(notes_prefs, "changed::sort-checked", G_CALLBACK(sort_checked_changed), NULL);
    }
    interface_prefs = optional_settings("org.gnome.desktop.interface");
    provider = gtk_css_provider_new();
    load_style();
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    if (interface_prefs) g_signal_connect(interface_prefs, "changed", G_CALLBACK(interface_changed), NULL);
    gtk_window_set_default_icon_name("org.stillo.Notes");
    store_init();
    if (notes_prefs) sync_init();
    GSimpleAction *quit = g_simple_action_new("quit", NULL);
    g_signal_connect(quit, "activate", G_CALLBACK(quit_action), app);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(quit));
    g_object_unref(quit);
    static const char *const quit_keys[] = {"<Control>q", NULL};
    gtk_application_set_accels_for_action(GTK_APPLICATION(app), "app.quit", quit_keys);
    offer_desktop_integration(app);
}

/* Logging out, shutting down or a kill: close every window first, so what was just typed is written
 * (each window saves when it closes), then quit. */
static gboolean save_and_quit(gpointer app) {
    transcribe_flush();
    GList *windows = g_list_copy(gtk_application_get_windows(GTK_APPLICATION(app)));
    for (GList *l = windows; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(windows);
    g_application_quit(G_APPLICATION(app));
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    g_set_prgname("stillo-notes");
    g_set_application_name("Notes");
    GtkApplication *app = gtk_application_new("org.stillo.Notes", G_APPLICATION_HANDLES_COMMAND_LINE);
    static const GOptionEntry entries[] = {
        {"quick", 'q', 0, G_OPTION_ARG_NONE, NULL, "Open a Quick Note window", NULL},
        {"new", 0, 0, G_OPTION_ARG_STRING, NULL, "Save TEXT as a new note and print its ID", "TEXT"},
        {"new-note", 'n', 0, G_OPTION_ARG_NONE, NULL, "Open the window on a new note", NULL},
        {"todo", 0, 0, G_OPTION_ARG_NONE, NULL, "A new to-do list (with --quick: in a Quick Note)", NULL},
        {"open", 'o', 0, G_OPTION_ARG_STRING, NULL, "Open the note with this ID", "ID"},
        {"search", 's', 0, G_OPTION_ARG_STRING, NULL, "Open the window searching for WORDS", "WORDS"},
        {"transcribe", 't', 0, G_OPTION_ARG_NONE, NULL, "Transcribe a call live into a note", NULL},
        {"whisper-model", 0, 0, G_OPTION_ARG_STRING, NULL, "Download a Whisper model (base, small, large-v3-turbo) and use it", "ID"},
        {"notion-sign-in", 0, 0, G_OPTION_ARG_NONE, NULL, "Sign in to Notion in the browser", NULL},
        {"notion-sign-out", 0, 0, G_OPTION_ARG_NONE, NULL, "Sign out of Notion", NULL},
        {"sync-now", 0, 0, G_OPTION_ARG_NONE, NULL, "Sync with Notion now", NULL},
        {NULL}};
    g_application_add_main_option_entries(G_APPLICATION(app), entries);
    g_signal_connect(app, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(command_line), NULL);
    g_unix_signal_add(SIGTERM, save_and_quit, app);
    g_unix_signal_add(SIGHUP, save_and_quit, app);
    g_unix_signal_add(SIGINT, save_and_quit, app);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
