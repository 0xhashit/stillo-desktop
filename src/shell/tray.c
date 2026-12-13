#include "shell.h"
#include "../plugins/plugins.h"
#include <gtk-layer-shell.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>

#ifdef HAVE_DBUSMENU
#include <libdbusmenu-gtk/menu.h>
#endif

#define WATCHER "org.kde.StatusNotifierWatcher"
#define WATCH_PATH "/StatusNotifierWatcher"
#define ITEM "org.kde.StatusNotifierItem"
#define PROPERTIES "org.freedesktop.DBus.Properties"

typedef struct {
    char *service, *path, *id;
    guint32 pid; /* of the owning process, to tell which plugin an item belongs to */
    GVariant *properties;
    guint notifier_subscription, properties_subscription;
    gboolean fetching, dirty;
    grefcount refs;
    gboolean removed;
} Item;

static GDBusConnection *bus;
static GHashTable *items;
static GPtrArray *views;
static GSettings *tray_settings;
static GSettings *widget_settings;

/* A plugin set to show on the desktop only keeps its top-bar items, but the bar leaves them out. */
static gboolean on_desktop_only(Item *item) {
    if (!widget_settings || !item->pid) return FALSE;
    g_autofree char *plugin = fg_plugins_for_pid(item->pid);
    return plugin && fg_desktop_widgets_hides_top_bar(plugin);
}

static int visible_limit(void) {
    return tray_settings ? g_settings_get_int(tray_settings, "tray-visible-items") : 6;
}

static const char watcher_xml[] =
    "<node><interface name='" WATCHER "'>"
    "<method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
    "<method name='RegisterStatusNotifierHost'><arg type='s' direction='in'/></method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierItemUnregistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierHostRegistered'/></interface></node>";

static GVariant *registered_items(void) {
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("as"));
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, items);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_variant_builder_add(&list, "s", (char *)key);
    return g_variant_builder_end(&list);
}

static void changed(const char *signal, const char *id) {
    g_dbus_connection_emit_signal(bus, NULL, WATCH_PATH, WATCHER, signal, g_variant_new("(s)", id), NULL);
    GVariantBuilder updates;
    g_variant_builder_init(&updates, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&updates, "{sv}", "RegisteredStatusNotifierItems", registered_items());
    g_dbus_connection_emit_signal(bus, NULL, WATCH_PATH, PROPERTIES, "PropertiesChanged",
        g_variant_new("(sa{sv}as)", WATCHER, &updates, NULL), NULL);
}

static const char *text_property(Item *item, const char *key) {
    const char *value = NULL;
    if (item->properties) g_variant_lookup(item->properties, key, "&s", &value);
    return value;
}

static GdkPixbuf *pixmap(GVariant *images) {
    GdkPixbuf *best = NULL;
    int score = G_MAXINT;
    GVariantIter iter;
    gint width, height;
    GVariant *bytes;
    g_variant_iter_init(&iter, images);
    while (g_variant_iter_next(&iter, "(ii@ay)", &width, &height, &bytes)) {
        gsize length = 0;
        const guint8 *argb = g_variant_get_fixed_array(bytes, &length, 1);
        int distance = width > 0 && width <= 256 ? ABS(22 - width) : G_MAXINT;
        if (height > 0 && height <= 256 && distance < score && length == (gsize)width * height * 4) {
            g_clear_object(&best);
            best = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, width, height);
            guint8 *pixels = gdk_pixbuf_get_pixels(best);
            for (gsize i = 0; i < length; i += 4) {
                pixels[i] = argb[i + 1]; pixels[i + 1] = argb[i + 2];
                pixels[i + 2] = argb[i + 3]; pixels[i + 3] = argb[i];
            }
            score = distance;
        }
        g_variant_unref(bytes);
    }
    if (!best) return NULL;
    int w = gdk_pixbuf_get_width(best), h = gdk_pixbuf_get_height(best);
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(best, MAX(1, w * 18 / MAX(w, h)),
        MAX(1, h * 18 / MAX(w, h)), GDK_INTERP_BILINEAR);
    g_object_unref(best);
    return scaled;
}

static gboolean has_icon(Item *item) {
    const char *name = text_property(item, "IconName");
    if (name && *name) return TRUE;
    g_autoptr(GVariant) pixels = item->properties ? g_variant_lookup_value(item->properties, "IconPixmap",
                                                                            G_VARIANT_TYPE("a(iiay)")) : NULL;
    return pixels && g_variant_n_children(pixels) > 0;
}

static GtkWidget *item_icon(Item *item) {
    gboolean attention = g_strcmp0(text_property(item, "Status"), "NeedsAttention") == 0;
    const char *name = attention ? text_property(item, "AttentionIconName") : NULL;
    if (!name || !*name) name = text_property(item, "IconName");
    GdkPixbuf *pixels = NULL;
    if (name && *name) {
        if (g_path_is_absolute(name)) {
            pixels = gdk_pixbuf_new_from_file_at_scale(name, 18, 18, TRUE, NULL);
        } else {
            const char *path = text_property(item, "IconThemePath");
            if (path && g_path_is_absolute(path)) {
                GtkIconTheme *local = gtk_icon_theme_new();
                gtk_icon_theme_prepend_search_path(local, path);
                pixels = gtk_icon_theme_load_icon(local, name, 18, GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
                g_object_unref(local);
            }
            if (!pixels && gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), name)) {
                GtkWidget *image = gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_MENU);
                gtk_image_set_pixel_size(GTK_IMAGE(image), 18);
                return image;
            }
        }
    }
    if (!pixels && item->properties) {
        GVariant *variants = attention ? g_variant_lookup_value(item->properties, "AttentionIconPixmap", G_VARIANT_TYPE("a(iiay)")) : NULL;
        if (variants) {
            pixels = pixmap(variants);
            g_variant_unref(variants);
        }
        if (!pixels) {
            variants = g_variant_lookup_value(item->properties, "IconPixmap", G_VARIANT_TYPE("a(iiay)"));
            if (variants) {
                pixels = pixmap(variants);
                g_variant_unref(variants);
            }
        }
    }
    if (!pixels) return gtk_image_new_from_icon_name("application-x-executable-symbolic", GTK_ICON_SIZE_MENU);
    GtkWidget *image = gtk_image_new_from_pixbuf(pixels);
    g_object_unref(pixels);
    return image;
}

#ifdef HAVE_DBUSMENU
static void open_menu(GtkWidget *button) {
    GtkWidget *menu = g_object_get_data(G_OBJECT(button), "tray-menu");
    GdkEvent *event = g_object_get_data(G_OBJECT(button), "menu-event");
    /* Tray menus take the dock menu's look (its CSS in dock.c): rounded, with corners that show what is
     * behind them, and a solid accent highlight. */
    gtk_style_context_add_class(gtk_widget_get_style_context(menu), "fg-dock-menu");
    GtkWidget *top = gtk_widget_get_toplevel(menu);
    if (GTK_IS_WINDOW(top)) {
        GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(top));
        if (visual && !gtk_widget_get_realized(top)) gtk_widget_set_visual(top, visual);
        gtk_style_context_add_class(gtk_widget_get_style_context(top), "fg-dock-menu-window");
    }
    gtk_menu_popup_at_widget(GTK_MENU(menu), button, GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, event);
    g_object_set_data(G_OBJECT(button), "waiting-for-menu", NULL);
    g_object_set_data(G_OBJECT(button), "menu-event", NULL);
}

static void menu_ready(DbusmenuClient *client, DbusmenuMenuitem *root, gpointer data) {
    (void)client;
    GtkWidget *button = data;
    if (root && g_object_get_data(G_OBJECT(button), "waiting-for-menu")) open_menu(button);
}

/* libdbusmenu-gtk connects its menu to the menu's DbusmenuClient and never disconnects. The client can outlive
 * the menu (a call still in flight holds it), and when the app then leaves the bus the client tells the freed
 * menu its root changed: the shell crashed this way as ChatGPT quit (2026-12-10). Disconnect everything aimed
 * at the menu when the menu goes. */
static void forget_menu_client(gpointer client, GObject *menu) {
    g_signal_handlers_disconnect_matched(client, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, menu);
    g_object_unref(client);
}

static void update_menu(GtkWidget *button, Item *item) {
    const char *path = NULL;
    if (item->properties) g_variant_lookup(item->properties, "Menu", "&o", &path);
    if (path && g_str_equal(path, "/")) path = NULL;
    if (g_strcmp0(g_object_get_data(G_OBJECT(button), "menu-path"), path) == 0) return;
    g_object_set_data_full(G_OBJECT(button), "menu-path", g_strdup(path), g_free);
    g_object_set_data(G_OBJECT(button), "waiting-for-menu", NULL);
    g_object_set_data(G_OBJECT(button), "menu-event", NULL);
    GtkWidget *previous = g_object_get_data(G_OBJECT(button), "tray-menu");
    if (previous) gtk_menu_detach(GTK_MENU(previous));
    g_object_set_data(G_OBJECT(button), "tray-menu", NULL);
    if (!path) return;
    DbusmenuGtkMenu *menu = dbusmenu_gtkmenu_new(item->service, (gchar *)path);
    g_object_weak_ref(G_OBJECT(menu), forget_menu_client, g_object_ref(dbusmenu_gtkmenu_get_client(menu)));
    g_object_set_data_full(G_OBJECT(button), "tray-menu", g_object_ref_sink(menu), g_object_unref);
    gtk_menu_attach_to_widget(GTK_MENU(menu), button, NULL);
    g_signal_connect_object(dbusmenu_gtkmenu_get_client(menu), "root-changed",
                            G_CALLBACK(menu_ready), button, 0);
}
#endif

static void item_action(Item *item, GtkWidget *button, gboolean context) {
    const char *path = NULL;
    gboolean menu_only = FALSE;
    if (item->properties) {
        g_variant_lookup(item->properties, "Menu", "&o", &path);
        if (!g_variant_lookup(item->properties, "ItemIsMenu", "b", &menu_only)) menu_only = path != NULL;
    }
    if (context || menu_only) {
#ifdef HAVE_DBUSMENU
        if (path && !g_str_equal(path, "/")) {
            DbusmenuGtkMenu *menu = g_object_get_data(G_OBJECT(button), "tray-menu");
            if (!menu) return;
            g_object_set_data_full(G_OBJECT(button), "menu-event", gtk_get_current_event(), (GDestroyNotify)gdk_event_free);
            g_object_set_data(G_OBJECT(button), "waiting-for-menu", GINT_TO_POINTER(1));
            if (dbusmenu_client_get_root(DBUSMENU_CLIENT(dbusmenu_gtkmenu_get_client(menu)))) open_menu(button);
            return;
        }
#endif
    }
    GtkWidget *top = gtk_widget_get_toplevel(button);
    int x = 0, y = 0;
    gtk_widget_translate_coordinates(button, top, gtk_widget_get_allocated_width(button) / 2,
                                     gtk_widget_get_allocated_height(button) / 2, &x, &y);
    int origin_x = 0, origin_y = 0;
    GdkMonitor *monitor = g_object_get_data(G_OBJECT(top), "fg-panel-monitor");
    if (gtk_layer_is_layer_window(GTK_WINDOW(top)) && monitor) {
        GdkRectangle area;
        gdk_monitor_get_geometry(monitor, &area);
        origin_x = area.x;
        origin_y = area.y;
    } else if (gtk_widget_get_window(top)) {
        gdk_window_get_origin(gtk_widget_get_window(top), &origin_x, &origin_y);
    }
    x += origin_x;
    y += origin_y;
    g_dbus_connection_call(bus, item->service, item->path, ITEM,
        context || menu_only ? "ContextMenu" : "Activate", g_variant_new("(ii)", x, y),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL, NULL);
}

static void clicked(GtkButton *button, gpointer data) {
    item_action(data, GTK_WIDGET(button), FALSE);
}

static gboolean other_button(GtkWidget *button, GdkEventButton *event, gpointer data) {
    Item *item = data;
    if (event->button == GDK_BUTTON_SECONDARY) {
        item_action(item, button, TRUE);
        return TRUE;
    }
    if (event->button == GDK_BUTTON_MIDDLE) {
        g_dbus_connection_call(bus, item->service, item->path, ITEM, "SecondaryActivate",
            g_variant_new("(ii)", (gint)event->x_root, (gint)event->y_root), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
            2000, NULL, NULL, NULL);
        return TRUE;
    }
    return FALSE;
}

static gboolean scroll_item(GtkWidget *button, GdkEventScroll *event, gpointer data) {
    (void)button;
    Item *item = data;
    gint delta = 0;
    const char *axis = "vertical";
    switch (event->direction) {
        case GDK_SCROLL_UP: delta = 1; break;
        case GDK_SCROLL_DOWN: delta = -1; break;
        case GDK_SCROLL_LEFT: axis = "horizontal"; delta = -1; break;
        case GDK_SCROLL_RIGHT: axis = "horizontal"; delta = 1; break;
        default: return FALSE;
    }
    g_dbus_connection_call(bus, item->service, item->path, ITEM, "Scroll", g_variant_new("(is)", delta, axis),
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL, NULL);
    return TRUE;
}

static void overflow_activate(GtkMenuItem *entry, gpointer data) {
    Item *item = data;
    GtkWidget *button = g_object_get_data(G_OBJECT(entry), "overflow-button");
    item_action(item, button, FALSE);
}

static void overflow_clicked(GtkButton *button, gpointer data) {
    (void)data;
    GPtrArray *hidden = g_object_get_data(G_OBJECT(button), "hidden-items");
    if (!hidden || !hidden->len) return;
    GtkWidget *menu = gtk_menu_new();
    for (guint i = 0; i < hidden->len; i++) {
        Item *item = g_hash_table_lookup(items, g_ptr_array_index(hidden, i));
        if (!item) continue;
        const char *title = text_property(item, "Title");
        if (!title || !*title) title = text_property(item, "Id");
        if (!title || !*title) title = item->service;
        GtkWidget *entry = gtk_menu_item_new();
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start(GTK_BOX(line), item_icon(item), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(line), gtk_label_new(title), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(entry), line);
        g_object_set_data(G_OBJECT(entry), "overflow-button", button);
        g_signal_connect(entry, "activate", G_CALLBACK(overflow_activate), item);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), entry);
    }
    gtk_menu_attach_to_widget(GTK_MENU(menu), GTK_WIDGET(button), NULL);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_widget(GTK_MENU(menu), GTK_WIDGET(button), GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, NULL);
}

static gboolean is_duplicate(GHashTable *seen, Item *item) {
    /* An app that registers both its bus name and its object path shows once. */
    const char *id = text_property(item, "Id");
    char *key = g_strconcat(item->service, "\x1f", id && *id ? id : item->path, NULL);
    if (g_hash_table_contains(seen, key)) {
        g_free(key);
        return TRUE;
    }
    g_hash_table_add(seen, key);
    return FALSE;
}

static void populate(GtkWidget *view) {
    GtkWidget *overflow = g_object_get_data(G_OBJECT(view), "tray-overflow");
    GHashTable *buttons = g_hash_table_new(g_str_hash, g_str_equal);
    GList *children = gtk_container_get_children(GTK_CONTAINER(view));
    for (GList *p = children; p; p = p->next) {
        if (p->data == overflow) continue;
        char *id = g_object_get_data(G_OBJECT(p->data), "tray-id");
        if (g_hash_table_contains(items, id)) g_hash_table_insert(buttons, id, p->data);
        else gtk_widget_destroy(p->data);
    }
    g_list_free(children);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GPtrArray *hidden = g_ptr_array_new_with_free_func(g_free);
    int shown = 0, limit = visible_limit();
    const char *last_service = NULL; /* one program's items (such as each Resource Monitor value) count once */
    GList *keys = g_list_sort(g_hash_table_get_keys(items), (GCompareFunc)g_strcmp0);
    /* Buttons follow the sorted IDs, which start with the owner's bus name, so one program's items (such as
     * each Resource Monitor value) stay side by side. A button made later, for an item that registered or
     * came back after the others, is moved into its place instead of being left at the end. */
    int position = 0;
    for (GList *p = keys; p; p = p->next) {
        Item *item = g_hash_table_lookup(items, p->data);
        GtkWidget *button = g_hash_table_lookup(buttons, item->id);
        /* Show an item once its properties arrive, so a bogus registration never adds a blank icon. */
        gboolean passive = !item->properties || g_strcmp0(text_property(item, "Status"), "Passive") == 0 ||
                           on_desktop_only(item);
        gboolean duplicate = item->properties && is_duplicate(seen, item);
        gboolean same_program = last_service && g_strcmp0(last_service, item->service) == 0;
        gboolean overflowed = !passive && !duplicate && !same_program && shown >= limit;
        if (overflowed) g_ptr_array_add(hidden, g_strdup(item->id));
        if (duplicate || overflowed) {
            if (button) gtk_widget_destroy(button);
            continue;
        }
        if (!passive && !same_program) shown++;
        if (!passive) last_service = item->service;
        if (!button) {
            button = gtk_button_new();
            g_object_set_data_full(G_OBJECT(button), "tray-id", g_strdup(item->id), g_free);
            gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
            g_signal_connect(button, "clicked", G_CALLBACK(clicked), item);
            g_signal_connect(button, "button-release-event", G_CALLBACK(other_button), item);
            g_signal_connect(button, "scroll-event", G_CALLBACK(scroll_item), item);
            gtk_widget_add_events(button, GDK_SCROLL_MASK);
            gtk_box_pack_start(GTK_BOX(view), button, FALSE, FALSE, 0);
        }
        gtk_box_reorder_child(GTK_BOX(view), button, position++);
        const char *title = text_property(item, "Title");
        if (!title || !*title) title = text_property(item, "Id");
        if (!title || !*title) title = item->service;
        gtk_widget_set_tooltip_text(button, title);
        const char *indicator_label = text_property(item, "XAyatanaLabel");
        char *accessible = indicator_label && *indicator_label ? g_strconcat(title, ", ", indicator_label, NULL) : g_strdup(title);
        atk_object_set_name(gtk_widget_get_accessible(button), accessible);
        g_free(accessible);
        GtkWidget *previous = gtk_bin_get_child(GTK_BIN(button));
        if (previous) gtk_widget_destroy(previous);
        if (indicator_label && *indicator_label) {
            GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
            /* An item with a label and no icon at all shows just the label. */
            if (has_icon(item)) gtk_box_pack_start(GTK_BOX(line), item_icon(item), FALSE, FALSE, 0);
            GtkWidget *label = gtk_label_new(indicator_label);
            gtk_label_set_max_width_chars(GTK_LABEL(label), 56);
            gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
            gtk_box_pack_start(GTK_BOX(line), label, FALSE, FALSE, 0);
            gtk_container_add(GTK_CONTAINER(button), line);
        } else gtk_container_add(GTK_CONTAINER(button), item_icon(item));
#ifdef HAVE_DBUSMENU
        update_menu(button, item);
#endif
        gtk_widget_set_no_show_all(button, passive);
        if (passive) gtk_widget_hide(button);
        else gtk_widget_show_all(button);
    }
    g_list_free(keys);
    g_hash_table_unref(buttons);
    g_hash_table_unref(seen);
    if (overflow) {
        g_autofree char *tip = g_strdup_printf("%u more status icon%s", hidden->len, hidden->len == 1 ? "" : "s");
        gtk_widget_set_tooltip_text(overflow, tip);
        atk_object_set_name(gtk_widget_get_accessible(overflow), tip);
        gtk_widget_set_visible(overflow, hidden->len > 0);
        g_object_set_data_full(G_OBJECT(overflow), "hidden-items", hidden, (GDestroyNotify)g_ptr_array_unref);
    } else {
        g_ptr_array_unref(hidden);
    }
}

static void refresh_views(void) {
    for (guint i = 0; i < views->len; i++) populate(g_ptr_array_index(views, i));
}

static void item_unref(Item *item) {
    if (!g_ref_count_dec(&item->refs)) return;
    g_free(item->id); g_free(item->service); g_free(item->path);
    g_clear_pointer(&item->properties, g_variant_unref);
    g_free(item);
}

static void remove_item(gpointer data) {
    Item *item = data;
    item->removed = TRUE;
    g_dbus_connection_signal_unsubscribe(bus, item->notifier_subscription);
    g_dbus_connection_signal_unsubscribe(bus, item->properties_subscription);
    item_unref(item);
}

static void fetch(Item *item);

static void properties_ready(GObject *source, GAsyncResult *result, gpointer data) {
    Item *item = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!item->removed) {
        item->fetching = FALSE;
        if (reply) {
            g_clear_pointer(&item->properties, g_variant_unref);
            item->properties = g_variant_get_child_value(reply, 0);
            refresh_views();
        }
        if (item->dirty) fetch(item);
    }
    if (reply) g_variant_unref(reply);
    item_unref(item);
}

static void fetch(Item *item) {
    if (item->fetching) {
        item->dirty = TRUE;
        return;
    }
    item->fetching = TRUE;
    item->dirty = FALSE;
    g_ref_count_inc(&item->refs);
    g_dbus_connection_call(bus, item->service, item->path, PROPERTIES, "GetAll", g_variant_new("(s)", ITEM),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 2500, NULL, properties_ready, item);
}

static void item_changed(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                         const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface;
    (void)signal; (void)parameters;
    fetch(data);
}

static void owner_changed(GDBusConnection *connection, const char *sender, const char *path, const char *interface,
                          const char *signal, GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal; (void)data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!*old_owner || g_str_equal(old_owner, new_owner)) return;
    GHashTableIter iter;
    gpointer value;
    GList *removed = NULL;
    g_hash_table_iter_init(&iter, items);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Item *item = value;
        if (g_str_equal(item->service, name)) {
            removed = g_list_prepend(removed, g_strdup(item->id));
            g_hash_table_iter_remove(&iter);
        }
    }
    if (removed) refresh_views();
    for (GList *p = removed; p; p = p->next) changed("StatusNotifierItemUnregistered", p->data);
    g_list_free_full(removed, g_free);
}

static char *unique_owner(const char *service) {
    if (*service == ':') return g_strdup(service);
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", service), G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE, 800, NULL, NULL);
    if (!reply) return NULL;
    char *owner = NULL;
    g_variant_get(reply, "(s)", &owner);
    g_variant_unref(reply);
    return owner;
}

/* Items are keyed by the owning connection, so a second registration of the same
 * object under its well-known name does not add a second icon. */
static void register_item(const char *name, const char *path) {
    char *service = unique_owner(name);
    if (!service) return;
    char *id = g_strconcat(service, path, NULL);
    if (!g_hash_table_contains(items, id)) {
        Item *item = g_new0(Item, 1);
        g_ref_count_init(&item->refs);
        item->id = g_strdup(id);
        item->service = g_strdup(service);
        item->path = g_strdup(path);
        GVariant *pid = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetConnectionUnixProcessID", g_variant_new("(s)", service), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 800, NULL, NULL);
        if (pid) {
            g_variant_get(pid, "(u)", &item->pid);
            g_variant_unref(pid);
        }
        item->notifier_subscription = g_dbus_connection_signal_subscribe(bus, service, ITEM, NULL,
            path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, item_changed, item, NULL);
        item->properties_subscription = g_dbus_connection_signal_subscribe(bus, service, PROPERTIES, "PropertiesChanged",
            path, ITEM, G_DBUS_SIGNAL_FLAGS_NONE, item_changed, item, NULL);
        g_hash_table_insert(items, g_strdup(id), item);
        changed("StatusNotifierItemRegistered", id);
        refresh_views();
        fetch(item);
    }
    g_free(id);
    g_free(service);
}

static void probe_children(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) {
        const char *xml;
        g_variant_get(reply, "(&s)", &xml);
        GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, NULL);
        for (int i = 0; node && node->nodes && node->nodes[i]; i++) {
            char *path = g_strconcat("/org/ayatana/NotificationItem/", node->nodes[i]->path, NULL);
            register_item(name, path);
            g_free(path);
        }
        if (node) g_dbus_node_info_unref(node);
        g_variant_unref(reply);
    }
    g_free(name);
}

static void probe_default(GObject *source, GAsyncResult *result, gpointer data) {
    char *name = data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (reply) {
        register_item(name, "/StatusNotifierItem");
        g_variant_unref(reply);
        g_free(name);
        return;
    }
    /* libayatana-appindicator exports its item below this path. */
    g_dbus_connection_call(bus, name, "/org/ayatana/NotificationItem", "org.freedesktop.DBus.Introspectable",
        "Introspect", NULL, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL, probe_children, name);
}

static void names_listed(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, NULL);
    if (!reply) return;
    GVariantIter *names;
    const char *name;
    g_variant_get(reply, "(as)", &names);
    while (g_variant_iter_next(names, "&s", &name)) {
        if (!g_str_has_prefix(name, "org.kde.StatusNotifierItem-")) continue;
        g_dbus_connection_call(bus, name, "/StatusNotifierItem", PROPERTIES, "Get",
            g_variant_new("(ss)", ITEM, "Id"), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL,
            probe_default, g_strdup(name));
    }
    g_variant_iter_free(names);
    g_variant_unref(reply);
}

/* After a shell restart, pick up items whose apps do not re-register with a new watcher. */
static void recover_items(void) {
    g_dbus_connection_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListNames", NULL, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, names_listed, NULL);
}

static void method(GDBusConnection *connection, const char *sender, const char *object, const char *interface,
                   const char *name, GVariant *params, GDBusMethodInvocation *call, gpointer data) {
    (void)connection; (void)object; (void)interface; (void)data;
    if (g_str_equal(name, "RegisterStatusNotifierHost")) {
        g_dbus_method_invocation_return_value(call, NULL);
        g_dbus_connection_emit_signal(bus, NULL, WATCH_PATH, WATCHER, "StatusNotifierHostRegistered", NULL, NULL);
        return;
    }
    const char *arg;
    g_variant_get(params, "(&s)", &arg);
    const char *service = sender, *path = arg;
    if (!g_variant_is_object_path(arg)) {
        if (!g_dbus_is_name(arg)) {
            g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                "Expected a service name or an item object path");
            return;
        }
        service = arg;
        path = "/StatusNotifierItem";
    }
    register_item(service, path);
    g_dbus_method_invocation_return_value(call, NULL);
}

static GVariant *property(GDBusConnection *connection, const char *sender, const char *object,
                          const char *interface, const char *name, GError **error, gpointer data) {
    (void)connection; (void)sender; (void)object; (void)interface; (void)error; (void)data;
    if (g_str_equal(name, "RegisteredStatusNotifierItems")) return registered_items();
    if (g_str_equal(name, "ProtocolVersion")) return g_variant_new_int32(0);
    return g_variant_new_boolean(TRUE);
}

static void view_destroyed(GtkWidget *view, gpointer data) {
    (void)data;
    g_ptr_array_remove_fast(views, view);
}

GtkWidget *fg_tray_view_new(void) {
    GtkWidget *view = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    GtkWidget *overflow = gtk_button_new_from_icon_name("pan-down-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(overflow), GTK_RELIEF_NONE);
    gtk_widget_set_no_show_all(overflow, TRUE);
    g_signal_connect(overflow, "clicked", G_CALLBACK(overflow_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(view), overflow, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(view), "tray-overflow", overflow);
    g_ptr_array_add(views, view);
    g_signal_connect(view, "destroy", G_CALLBACK(view_destroyed), NULL);
    populate(view);
    return view;
}

static void stop_with_shell(gpointer data) {
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != GPOINTER_TO_INT(data)) _exit(1);
}

static void start_tray_process(const char *command, const char *argument) {
    char *program = g_find_program_in_path(command);
    if (!program) return;
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_set_child_setup(launcher, stop_with_shell, GINT_TO_POINTER(getpid()), NULL);
    GError *error = NULL;
    const char *argv[] = {program, argument, NULL};
    GSubprocess *child = g_subprocess_launcher_spawnv(launcher, argv, &error);
    if (error) {
        g_warning("Could not start %s: %s", command, error->message);
        g_error_free(error);
    }
    g_clear_object(&child);
    g_object_unref(launcher);
    g_free(program);
}

static void watcher_acquired(GDBusConnection *connection, const char *name, gpointer data) {
    (void)connection; (void)name; (void)data;
    recover_items();
    if (!fg_stillo_session()) return;
    if (g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "x11") == 0)
        start_tray_process("stillo-tray-bridge", NULL);
    /* No nm-applet: the quick settings panel shows networks and the shell answers Wi-Fi password requests. */
}

static void limit_changed(GSettings *source, const char *key, gpointer data) {
    (void)source; (void)key; (void)data;
    refresh_views();
}

void fg_tray_init(GDBusConnection *connection) {
    views = g_ptr_array_new();
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    GSettingsSchema *schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.dock", TRUE) : NULL;
    if (schema) {
        tray_settings = g_settings_new_full(schema, NULL, NULL);
        g_signal_connect(tray_settings, "changed::tray-visible-items", G_CALLBACK(limit_changed), NULL);
        g_settings_schema_unref(schema);
    }
    schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop.widgets", TRUE) : NULL;
    if (schema) {
        widget_settings = g_settings_new_full(schema, NULL, NULL);
        g_signal_connect(widget_settings, "changed::placement", G_CALLBACK(limit_changed), NULL);
        g_settings_schema_unref(schema);
    }
    fg_plugins_watch((void (*)(gpointer))refresh_views, NULL);
    items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, remove_item);
    if (!connection) return;
    bus = connection;
    static const GDBusInterfaceVTable vtable = {.method_call = method, .get_property = property};
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    GError *error = NULL;
    guint registration = g_dbus_connection_register_object(bus, WATCH_PATH, info->interfaces[0], &vtable, NULL, NULL, &error);
    g_dbus_node_info_unref(info);
    if (!registration) {
        g_printerr("Tray watcher registration: %s\n", error->message);
        g_clear_error(&error);
        return;
    }
    g_bus_own_name_on_connection(bus, WATCHER, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, watcher_acquired, NULL, NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, owner_changed, NULL, NULL);
}
