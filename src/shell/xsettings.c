#include "shell.h"

#include <glib-unix.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>

/* XSETTINGS uses 4-byte alignment and advertises the writer's byte order. */
typedef struct {
    xcb_connection_t *connection;
    xcb_window_t owner;
    xcb_atom_t property;
    guint32 serial;
} XSettings;

static XSettings settings;

static xcb_atom_t intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, FALSE, strlen(name), name), NULL);
    xcb_atom_t atom = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return atom;
}

static void closed(void) {
    if (settings.connection) xcb_disconnect(settings.connection);
    settings = (XSettings){0};
}

static gboolean x_event(gint fd, GIOCondition condition, gpointer data) {
    (void)fd; (void)data;
    gboolean stop = (condition & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) != 0;
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_event(settings.connection))) {
        if ((event->response_type & 0x7f) == XCB_SELECTION_CLEAR) stop = TRUE;
        free(event);
    }
    if (!stop && !xcb_connection_has_error(settings.connection)) return G_SOURCE_CONTINUE;
    closed();
    return G_SOURCE_REMOVE;
}

static gboolean claim(void) {
    if (!g_getenv("DISPLAY")) return FALSE;
    int screen_number;
    xcb_connection_t *c = xcb_connect(NULL, &screen_number);
    if (xcb_connection_has_error(c)) {
        xcb_disconnect(c);
        return FALSE;
    }
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < screen_number && screens.rem; i++) xcb_screen_next(&screens);
    if (!screens.rem) {
        xcb_disconnect(c);
        return FALSE;
    }
    xcb_screen_t *screen = screens.data;
    char *selection_name = g_strdup_printf("_XSETTINGS_S%d", screen_number);
    xcb_atom_t selection = intern(c, selection_name);
    g_free(selection_name);
    xcb_atom_t manager = intern(c, "MANAGER");
    xcb_atom_t property = intern(c, "_XSETTINGS_SETTINGS");
    if (!selection || !manager || !property) {
        xcb_disconnect(c);
        return FALSE;
    }

    /* Acquire only a free selection. The grab prevents two shell instances racing. */
    xcb_grab_server(c);
    xcb_get_selection_owner_reply_t *previous = xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, selection), NULL);
    if (!previous || previous->owner != XCB_WINDOW_NONE) {
        free(previous);
        xcb_ungrab_server(c);
        xcb_disconnect(c);
        return FALSE;
    }
    free(previous);
    xcb_window_t owner = xcb_generate_id(c);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(c, XCB_COPY_FROM_PARENT, owner, screen->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_EVENT_MASK, &mask);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, owner, XCB_ATOM_WM_NAME,
                        XCB_ATOM_STRING, 8, 6, "Stillo");
    xcb_flush(c);
    xcb_generic_event_t *event = xcb_wait_for_event(c);
    xcb_timestamp_t time = XCB_CURRENT_TIME;
    if (event && (event->response_type & 0x7f) == XCB_PROPERTY_NOTIFY)
        time = ((xcb_property_notify_event_t *)event)->time;
    free(event);
    xcb_set_selection_owner(c, owner, selection, time);
    xcb_ungrab_server(c);
    xcb_client_message_event_t announce = {.response_type = XCB_CLIENT_MESSAGE, .format = 32,
        .window = screen->root, .type = manager, .data.data32 = {time, selection, owner, 0, 0}};
    xcb_send_event(c, FALSE, screen->root, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&announce);
    xcb_flush(c);
    settings = (XSettings){.connection = c, .owner = owner, .property = property};
    g_unix_fd_add(xcb_get_file_descriptor(c), G_IO_IN | G_IO_ERR | G_IO_HUP, x_event, NULL);
    return TRUE;
}

static void append_aligned(GByteArray *wire, const char *text, gsize length) {
    static const guint8 zero[4];
    g_byte_array_append(wire, (const guint8 *)text, length);
    g_byte_array_append(wire, zero, (4 - (wire->len % 4)) % 4);
}

static void setting_header(GByteArray *wire, const char *name, guint8 type) {
    const guint8 header[2] = {type, 0};
    guint16 name_len = strlen(name);
    g_byte_array_append(wire, header, sizeof header);
    g_byte_array_append(wire, (const guint8 *)&name_len, sizeof name_len);
    append_aligned(wire, name, name_len);
    g_byte_array_append(wire, (const guint8 *)&settings.serial, sizeof settings.serial);
}

static void string_setting(GByteArray *wire, const char *name, const char *value) {
    setting_header(wire, name, 1);
    guint32 value_len = strlen(value);
    g_byte_array_append(wire, (const guint8 *)&value_len, sizeof value_len);
    append_aligned(wire, value, value_len);
}

static gint32 xft_dpi, window_scale = 1, unscaled_dpi;
static char *last_theme, *last_icons, *last_buttons;
/* Font settings follow org.gnome.desktop.interface; X11 toolkits only see them through XSETTINGS. */
static char *font_name, *hint_style, *rgba_order;
static gint32 antialias = -1, hinting = -1;
static gboolean last_animations, published;

/* Xft/DPI carries the text scale to X11 and Xwayland toolkits, in 1024ths of a dot per inch. */
void fg_xsettings_set_dpi(int dpi) {
    if (dpi == xft_dpi) return;
    xft_dpi = dpi;
    if (published) fg_xsettings_publish(last_theme, last_icons, last_buttons, last_animations);
}

/* GTK draws at Gdk/WindowScalingFactor (whole numbers) and sizes text from Gdk/UnscaledDPI;
 * other toolkits read only Xft/DPI, which carries the whole factor. */
void fg_xsettings_set_scale(int scale, int unscaled) {
    if (scale < 1) scale = 1;
    if (scale == window_scale && unscaled == unscaled_dpi) return;
    window_scale = scale;
    unscaled_dpi = unscaled;
    if (published) fg_xsettings_publish(last_theme, last_icons, last_buttons, last_animations);
}

/* antialiasing is none, grayscale or rgba; hint is none, slight, medium or full; rgba is the subpixel order. */
void fg_xsettings_set_font(const char *font, const char *antialiasing, const char *hint, const char *rgba) {
    g_free(font_name);
    font_name = g_strdup(font && *font ? font : NULL);
    antialias = antialiasing ? !g_str_equal(antialiasing, "none") : -1;
    hinting = hint ? !g_str_equal(hint, "none") : -1;
    g_free(hint_style);
    hint_style = hint ? g_strconcat("hint", g_str_equal(hint, "none") ? "none" : hint, NULL) : NULL;
    g_free(rgba_order);
    rgba_order = antialiasing ? g_strdup(g_str_equal(antialiasing, "rgba") && rgba ? rgba : "none") : NULL;
    if (published) fg_xsettings_publish(last_theme, last_icons, last_buttons, last_animations);
}

static void int_setting(GByteArray *wire, const char *name, gint32 value) {
    setting_header(wire, name, 0);
    g_byte_array_append(wire, (const guint8 *)&value, sizeof value);
}

void fg_xsettings_publish(const char *theme, const char *icons, const char *buttons, gboolean animations) {
    if (theme != last_theme) { g_free(last_theme); last_theme = g_strdup(theme); }
    if (icons != last_icons) { g_free(last_icons); last_icons = g_strdup(icons); }
    if (buttons != last_buttons) { g_free(last_buttons); last_buttons = g_strdup(buttons); }
    last_animations = animations;
    published = TRUE;
    if (!settings.connection && !claim()) return;
    if (xcb_connection_has_error(settings.connection)) return;
    GByteArray *wire = g_byte_array_new();
    const guint8 header[4] = {G_BYTE_ORDER == G_BIG_ENDIAN, 0, 0, 0};
    guint32 count = 0;
    settings.serial++;
    g_byte_array_append(wire, header, sizeof header);
    g_byte_array_append(wire, (const guint8 *)&settings.serial, sizeof settings.serial);
    g_byte_array_append(wire, (const guint8 *)&count, sizeof count); // patched below
    string_setting(wire, "Net/ThemeName", theme);
    string_setting(wire, "Net/IconThemeName", icons);
    string_setting(wire, "Gtk/DecorationLayout", buttons);
    int_setting(wire, "Gtk/EnableAnimations", animations ? 1 : 0);
    count = 4;
    if (xft_dpi > 0) {
        int_setting(wire, "Xft/DPI", xft_dpi);
        count++;
    }
    if (unscaled_dpi > 0) {
        int_setting(wire, "Gdk/WindowScalingFactor", window_scale);
        int_setting(wire, "Gdk/UnscaledDPI", unscaled_dpi);
        count += 2;
    }
    if (font_name) {
        string_setting(wire, "Gtk/FontName", font_name);
        count++;
    }
    if (antialias >= 0) {
        int_setting(wire, "Xft/Antialias", antialias);
        string_setting(wire, "Xft/RGBA", rgba_order);
        count += 2;
    }
    if (hinting >= 0) {
        int_setting(wire, "Xft/Hinting", hinting);
        string_setting(wire, "Xft/HintStyle", hint_style);
        count += 2;
    }
    memcpy(wire->data + 8, &count, sizeof count);
    xcb_change_property(settings.connection, XCB_PROP_MODE_REPLACE, settings.owner, settings.property,
                        settings.property, 8, wire->len, wire->data);
    xcb_flush(settings.connection);
    g_byte_array_unref(wire);
}
