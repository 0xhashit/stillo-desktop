/* stillo-window-menu: the menu of an app window, opened by the window manager or compositor where a title bar
 * was right-clicked (or Alt+Space was pressed in a GTK app). Prints the chosen action (pip, minimize, maximize
 * or close) and exits; Escape or a click outside exits with status 1 and no output.
 * On Wayland the menu is drawn inside a transparent overlay covering the display, so that a click anywhere
 * else closes it. On Xorg it is a popup window holding a pointer and keyboard grab. */
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>
#include <gdk/gdkwayland.h>
#include <stdio.h>
#include <string.h>

static int at_x, at_y;
static gboolean is_pip, is_maximized;
static GtkWidget *menu;

static GOptionEntry entries[] = {
    {"x", 0, 0, G_OPTION_ARG_INT, &at_x, "Horizontal position in the desktop layout", "X"},
    {"y", 0, 0, G_OPTION_ARG_INT, &at_y, "Vertical position in the desktop layout", "Y"},
    {"pip", 0, 0, G_OPTION_ARG_NONE, &is_pip, "The window is in picture in picture", NULL},
    {"maximized", 0, 0, G_OPTION_ARG_NONE, &is_maximized, "The window fills its display", NULL},
    {NULL, 0, 0, 0, NULL, NULL, NULL},
};

static const char style[] =
    ".fg-window-menu { background-color: @theme_bg_color; border: 1px solid alpha(@theme_fg_color, 0.14);"
    "  border-radius: 10px; padding: 5px; box-shadow: 0 6px 18px alpha(black, 0.28); margin: 14px; }"
    ".fg-window-menu button { border: none; background: none; box-shadow: none; border-radius: 6px;"
    "  padding: 5px 10px; min-height: 0; }"
    ".fg-window-menu button:hover, .fg-window-menu button:focus { background-color: @theme_selected_bg_color;"
    "  color: @theme_selected_fg_color; }"
    ".fg-window-menu button:hover label, .fg-window-menu button:focus label { color: @theme_selected_fg_color; }"
    ".fg-window-menu .accel { opacity: 0.6; margin-left: 24px; }"
    ".fg-window-menu separator { margin: 4px 6px; }"
    ".fg-window-menu.flat { margin: 0; box-shadow: none; }"
    "window.fg-window-menu-surface { background: transparent; }";

static void choose(GtkButton *button, gpointer action) {
    (void)button;
    printf("%s\n", (const char *)action);
    fflush(stdout);
    exit(0);
}

static void cancel(void) {
    exit(1);
}

/* The first accelerator of a Stillo shortcut, in the person's keyboard words ("Super+P"). */
static char *shortcut_label(const char *key) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ?
        g_settings_schema_source_lookup(source, "org.stillo.desktop.keybindings", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, key)) return NULL;
    g_autoptr(GSettings) settings = g_settings_new_full(schema, NULL, NULL);
    g_auto(GStrv) values = g_settings_get_strv(settings, key);
    guint sym = 0;
    GdkModifierType mods = 0;
    if (!values[0]) return NULL;
    gtk_accelerator_parse(values[0], &sym, &mods);
    return sym ? gtk_accelerator_get_label(sym, mods) : NULL;
}

static GtkWidget *item(GtkWidget *box, const char *text, const char *action, const char *shortcut, gboolean checked) {
    GtkWidget *button = gtk_button_new();
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *mark = gtk_image_new_from_icon_name(checked ? "object-select-symbolic" : NULL, GTK_ICON_SIZE_MENU);
    gtk_widget_set_size_request(mark, 16, 16);
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_pack_start(GTK_BOX(row), mark, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), label, TRUE, TRUE, 0);
    g_autofree char *keys = shortcut ? shortcut_label(shortcut) : NULL;
    if (keys) {
        GtkWidget *accel = gtk_label_new(keys);
        gtk_style_context_add_class(gtk_widget_get_style_context(accel), "accel");
        gtk_box_pack_end(GTK_BOX(row), accel, FALSE, FALSE, 0);
    }
    gtk_container_add(GTK_CONTAINER(button), row);
    g_signal_connect(button, "clicked", G_CALLBACK(choose), (gpointer)action);
    gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);
    return button;
}

static GtkWidget *build_menu(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "fg-window-menu");
    GtkWidget *first = item(box, "Picture in Picture", "pip", "picture-in-picture", is_pip);
    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    item(box, "Minimize", "minimize", "minimize", FALSE);
    item(box, is_maximized ? "Restore" : "Maximize", "maximize", is_maximized ? "restore" : "maximize", FALSE);
    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    item(box, "Close", "close", "close", FALSE);
    g_object_set_data(G_OBJECT(box), "first", first);
    return box;
}

static gboolean key_press(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    (void)widget;
    (void)data;
    if (event->keyval == GDK_KEY_Escape) cancel();
    return FALSE;
}

/* A press outside the drawn menu closes it, as in any menu. */
static gboolean button_press(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    (void)data;
    GtkAllocation box;
    gtk_widget_get_allocation(menu, &box);
    int x, y;
    if (!gtk_widget_translate_coordinates(widget, menu, (int)event->x, (int)event->y, &x, &y) ||
        x < 0 || y < 0 || x >= box.width || y >= box.height) cancel();
    return FALSE;
}

static GdkMonitor *monitor_at(int x, int y, GdkRectangle *geometry) {
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(gdk_display_get_default(), x, y);
    if (monitor) gdk_monitor_get_geometry(monitor, geometry);
    return monitor;
}

/* Keep the whole menu on the display where it opens, flipping it to the other side of the pointer. */
static void fit(GdkRectangle area, int width, int height, int *x, int *y) {
    if (*x + width > area.x + area.width) *x = MAX(area.x, *x - width);
    if (*y + height > area.y + area.height) *y = MAX(area.y, *y - height);
}

/* The click that opened the menu may still hold an implicit grab until the button is released, so keep trying. */
static gboolean try_grab(gpointer window) {
    static int tries;
    GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
    GdkWindow *surface = gtk_widget_get_window(window);
    if (surface && gdk_seat_grab(seat, surface, GDK_SEAT_CAPABILITY_ALL, TRUE, NULL, NULL, NULL, NULL) == GDK_GRAB_SUCCESS)
        return G_SOURCE_REMOVE;
    return ++tries < 150 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static void grab_on_map(GtkWidget *window, gpointer data) {
    (void)data;
    if (try_grab(window)) g_timeout_add(20, try_grab, window);
}

int main(int argc, char **argv) {
    g_autoptr(GError) error = NULL;
    if (!gtk_init_with_args(&argc, &argv, "- window menu", entries, NULL, &error)) {
        fprintf(stderr, "stillo-window-menu: %s\n", error ? error->message : "cannot open display");
        return 2;
    }
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, style, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    gboolean wayland = GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()) && gtk_layer_is_supported();
    /* Without a compositor on Xorg there is no transparency to draw a shadow into. */
    gboolean shadowed = wayland || gdk_screen_is_composited(gdk_screen_get_default());
    menu = build_menu();
    if (!shadowed) gtk_style_context_add_class(gtk_widget_get_style_context(menu), "flat");
    GtkRequisition size;
    gtk_widget_show_all(menu);
    gtk_widget_get_preferred_size(menu, NULL, &size);
    GdkRectangle area = {0, 0, 1 << 15, 1 << 15};
    GdkMonitor *monitor = monitor_at(at_x, at_y, &area);
    /* The menu's margin holds its shadow, so its visible corner sits under the pointer. */
    const int shadow = shadowed ? 14 : 0;
    int x = at_x - shadow, y = at_y - shadow;
    fit(area, size.width - shadow, size.height - shadow, &x, &y);
    GtkWidget *window;
    if (wayland) {
        window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "stillo-window-menu");
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        if (monitor) gtk_layer_set_monitor(GTK_WINDOW(window), monitor);
        for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; ++edge)
            gtk_layer_set_anchor(GTK_WINDOW(window), edge, TRUE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), -1);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        GdkVisual *rgba = gdk_screen_get_rgba_visual(gdk_screen_get_default());
        if (rgba) gtk_widget_set_visual(window, rgba);
        gtk_widget_set_app_paintable(window, TRUE);
        gtk_style_context_add_class(gtk_widget_get_style_context(window), "fg-window-menu-surface");
        GtkWidget *place = gtk_fixed_new();
        gtk_fixed_put(GTK_FIXED(place), menu, x - area.x, y - area.y);
        gtk_container_add(GTK_CONTAINER(window), place);
    } else {
        window = gtk_window_new(GTK_WINDOW_POPUP);
        gtk_window_set_type_hint(GTK_WINDOW(window), GDK_WINDOW_TYPE_HINT_POPUP_MENU);
        GdkVisual *rgba = gdk_screen_get_rgba_visual(gdk_screen_get_default());
        if (rgba && shadowed) {
            gtk_widget_set_visual(window, rgba);
            gtk_widget_set_app_paintable(window, TRUE);
            gtk_style_context_add_class(gtk_widget_get_style_context(window), "fg-window-menu-surface");
        }
        gtk_window_move(GTK_WINDOW(window), x, y);
        gtk_container_add(GTK_CONTAINER(window), menu);
        g_signal_connect(window, "map", G_CALLBACK(grab_on_map), NULL);
    }
    gtk_widget_add_events(window, GDK_BUTTON_PRESS_MASK | GDK_KEY_PRESS_MASK);
    g_signal_connect(window, "key-press-event", G_CALLBACK(key_press), NULL);
    g_signal_connect(window, "button-press-event", G_CALLBACK(button_press), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(cancel), NULL);
    gtk_widget_show_all(window);
    gtk_widget_grab_focus(g_object_get_data(G_OBJECT(menu), "first"));
    gtk_main();
    return 1;
}
