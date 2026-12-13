#include <gio/gio.h>
#include <glib-unix.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/shape.h>
#include <string.h>
#include <sys/socket.h>
#include <stdint.h>
#include <unistd.h>

#define ICON_SIZE 24
#define ITEM "org.kde.StatusNotifierItem"
#define ITEM_PATH "/StatusNotifierItem"
#define WATCHER "org.kde.StatusNotifierWatcher"

typedef struct {
    Window window, socket;
    Damage damage;
    Colormap colors;
    GDBusConnection *bus;
    guint registration, watch, refresh, park;
    char *id, *title, *host;
    GBytes *pixels;
    gboolean mapped;
} Icon;

static Display *display;
static Window root, manager;
static Atom selection, opcode, xembed, embed_info, title_atom;
static int damage_event, x_error;
static gboolean have_xtest;
static int compositor_input = -1;
static GHashTable *icons;
static GMainLoop *loop;
static char *bus_address;
static GDBusNodeInfo *info;
static Time timestamp;

static const char xml[] =
    "<node><interface name='" ITEM "'>"
    "<property name='Category' type='s' access='read'/>"
    "<property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/>"
    "<property name='IconName' type='s' access='read'/>"
    "<property name='IconPixmap' type='a(iiay)' access='read'/>"
    "<property name='ItemIsMenu' type='b' access='read'/>"
    "<method name='Activate'><arg type='i'/><arg type='i'/></method>"
    "<method name='SecondaryActivate'><arg type='i'/><arg type='i'/></method>"
    "<method name='ContextMenu'><arg type='i'/><arg type='i'/></method>"
    "<method name='Scroll'><arg type='i'/><arg type='s'/></method>"
    "<signal name='NewIcon'/><signal name='NewTitle'/><signal name='NewStatus'><arg type='s'/></signal>"
    "</interface></node>";

static int record_error(Display *d, XErrorEvent *event) {
    (void)d;
    x_error = event->error_code;
    return 0;
}

static void notify(Icon *icon, const char *signal, GVariant *args) {
    if (icon->bus)
        g_dbus_connection_emit_signal(icon->bus, NULL, ITEM_PATH, ITEM, signal, args, NULL);
}

static guchar channel(unsigned long pixel, unsigned long mask) {
    if (!mask) return 0;
    while (!(mask & 1)) { mask >>= 1; pixel >>= 1; }
    return ((pixel & mask) * 255 + mask / 2) / mask;
}

static gboolean refresh(gpointer data) {
    Icon *icon = data;
    icon->refresh = 0;
    XWindowAttributes attr;
    if (!XGetWindowAttributes(display, icon->window, &attr) || attr.map_state != IsViewable
        || attr.width < ICON_SIZE || attr.height < ICON_SIZE) return G_SOURCE_REMOVE;
    x_error = 0;
    Pixmap pixmap = XCompositeNameWindowPixmap(display, icon->window);
    XImage *image = XGetImage(display, pixmap, 0, 0, ICON_SIZE, ICON_SIZE, AllPlanes, ZPixmap);
    XFreePixmap(display, pixmap);
    if (!image || x_error) {
        if (image) XDestroyImage(image);
        return G_SOURCE_REMOVE;
    }
    XRenderPictFormat *format = XRenderFindVisualFormat(display, attr.visual);
    unsigned long alpha = format && format->type == PictTypeDirect ?
        ((unsigned long)format->direct.alphaMask << format->direct.alpha) : 0;
    guchar *argb = g_malloc(4 * ICON_SIZE * ICON_SIZE);
    for (int y = 0; y < ICON_SIZE; y++) for (int x = 0; x < ICON_SIZE; x++) {
        unsigned long pixel = XGetPixel(image, x, y);
        guchar *out = argb + 4 * (y * ICON_SIZE + x);
        out[0] = alpha ? channel(pixel, alpha) : 255;
        out[1] = channel(pixel, attr.visual->red_mask);
        out[2] = channel(pixel, attr.visual->green_mask);
        out[3] = channel(pixel, attr.visual->blue_mask);
        /* XRender stores premultiplied components; SNI pixmaps use straight ARGB. */
        if (alpha && out[0] > 0 && out[0] < 255)
            for (int c = 1; c < 4; c++) out[c] = MIN(255u, (out[c] * 255u + out[0]/2) / out[0]);
    }
    XDestroyImage(image);
    GBytes *next = g_bytes_new_take(argb, 4 * ICON_SIZE * ICON_SIZE);
    if (icon->pixels && g_bytes_equal(icon->pixels, next)) g_bytes_unref(next);
    else {
        g_clear_pointer(&icon->pixels, g_bytes_unref);
        icon->pixels = next;
        notify(icon, "NewIcon", NULL);
    }
    return G_SOURCE_REMOVE;
}

static void schedule(Icon *icon) {
    if (!icon->refresh) icon->refresh = g_timeout_add(40, refresh, icon);
}

static void read_mapped(Icon *icon) {
    Atom type;
    int format;
    unsigned long count, left;
    unsigned char *value = NULL;
    gboolean mapped = TRUE;
    if (XGetWindowProperty(display, icon->window, embed_info, 0, 2, False, embed_info,
                           &type, &format, &count, &left, &value) == Success
        && format == 32 && count == 2) mapped = (((unsigned long *)value)[1] & 1) != 0;
    if (value) XFree(value);
    if (mapped) { XMapWindow(display, icon->window); schedule(icon); }
    else XUnmapWindow(display, icon->window);
    if (mapped != icon->mapped) {
        icon->mapped = mapped;
        notify(icon, "NewStatus", g_variant_new("(s)", mapped ? "Active" : "Passive"));
    }
}

static void read_title(Icon *icon) {
    Atom type;
    int format;
    unsigned long count, left;
    unsigned char *value = NULL;
    char *title = NULL;
    if (XGetWindowProperty(display, icon->window, title_atom, 0, 128, False, AnyPropertyType,
                           &type, &format, &count, &left, &value) == Success
        && format == 8 && count && g_utf8_validate((const char *)value, count, NULL))
        title = g_strndup((const char *)value, count);
    if (value) XFree(value);
    if (!title) {
        char *legacy = NULL;
        if (XFetchName(display, icon->window, &legacy) && legacy) {
            title = g_utf8_make_valid(legacy, -1);
            XFree(legacy);
        }
    }
    if (!title) title = g_strdup(icon->id);
    g_free(icon->title);
    icon->title = title;
    notify(icon, "NewTitle", NULL);
}

static GVariant *property(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                          const char *name, GError **error, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)error;
    Icon *icon = data;
    if (g_str_equal(name, "IconPixmap")) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
        if (icon->pixels) g_variant_builder_add(&b, "(ii@ay)", ICON_SIZE, ICON_SIZE,
            g_variant_new_from_bytes(G_VARIANT_TYPE("ay"), icon->pixels, TRUE));
        return g_variant_builder_end(&b);
    }
    if (g_str_equal(name, "Id")) return g_variant_new_string(icon->id);
    if (g_str_equal(name, "Title")) return g_variant_new_string(icon->title);
    if (g_str_equal(name, "Status")) return g_variant_new_string(icon->mapped ? "Active" : "Passive");
    if (g_str_equal(name, "Category")) return g_variant_new_string("ApplicationStatus");
    if (g_str_equal(name, "ItemIsMenu")) return g_variant_new_boolean(FALSE);
    return g_variant_new_string("");
}

static gboolean park(gpointer data) {
    Icon *icon = data;
    icon->park = 0;
    XShapeCombineRectangles(display, icon->socket, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
    XMoveWindow(display, icon->socket, -2 * ICON_SIZE, -2 * ICON_SIZE);
    XFlush(display);
    return G_SOURCE_REMOVE;
}

static void button(Icon *icon, int number, int x, int y) {
    Window target = icon->window, child, r;
    int local_x = ICON_SIZE / 2, local_y = ICON_SIZE / 2, px, py;
    unsigned int mask;
    if (!XQueryPointer(display, root, &r, &child, &px, &py, &local_x, &local_y, &mask)) return;
    XMoveWindow(display, icon->socket, x - ICON_SIZE/2, y - ICON_SIZE/2);
    while (XTranslateCoordinates(display, root, target, x, y, &local_x, &local_y, &child) && child)
        target = child;
    XWindowAttributes attr;
    if (!XGetWindowAttributes(display, target, &attr)) return;
    if (compositor_input >= 0) {
        /* Only the parent compositor holds the peer. Modern rootless Xwayland
         * needs Wayland seat input when its XTEST emulation is unavailable. */
        XShapeCombineMask(display, icon->socket, ShapeInput, 0, 0, None, ShapeSet);
        XRaiseWindow(display, icon->socket);
        XSync(display, False);
        const uint32_t click[] = {(uint32_t)icon->socket, (uint32_t)number};
        send(compositor_input, click, sizeof(click), MSG_DONTWAIT | MSG_NOSIGNAL);
    } else if ((attr.all_event_masks & ButtonPressMask) || !have_xtest) {
        XButtonEvent event = { .type = ButtonPress, .display = display, .window = target, .root = root,
            .time = timestamp, .x = local_x, .y = local_y, .x_root = x, .y_root = y,
            .button = (unsigned)number, .same_screen = True };
        XSendEvent(display, target, True, ButtonPressMask, (XEvent *)&event);
        event.type = ButtonRelease;
        event.state = Button1Mask << (number - 1);
        XSendEvent(display, target, True, ButtonReleaseMask, (XEvent *)&event);
    } else {
        /* XI2 toolkits ignore core SendEvent. Enable input on this socket only while
         * replaying the click; leave the physical pointer in its original position. */
        XGrabServer(display);
        XMoveWindow(display, icon->socket, px - ICON_SIZE/2, py - ICON_SIZE/2);
        XShapeCombineMask(display, icon->socket, ShapeInput, 0, 0, None, ShapeSet);
        XRaiseWindow(display, icon->socket);
        if (XQueryPointer(display, root, &r, &child, &px, &py, &local_x, &local_y, &mask)
            && child == icon->socket && !(mask & (Button1Mask|Button2Mask|Button3Mask|Button4Mask|Button5Mask))
            && XGrabPointer(display, icon->socket, False, 0, GrabModeAsync, GrabModeAsync,
                            None, None, CurrentTime) == GrabSuccess) {
            XUngrabPointer(display, CurrentTime);
            XTestFakeButtonEvent(display, number, True, 0);
            XTestFakeButtonEvent(display, number, False, 0);
            XSync(display, False);
        }
        XShapeCombineRectangles(display, icon->socket, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
        XMoveWindow(display, icon->socket, x - ICON_SIZE/2, y - ICON_SIZE/2);
        XUngrabServer(display);
    }
    XFlush(display);
    if (icon->park) g_source_remove(icon->park);
    icon->park = g_timeout_add(150, park, icon);
}

static void method(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                   const char *name, GVariant *args, GDBusMethodInvocation *call, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface;
    Icon *icon = data;
    if (g_strcmp0(icon->host, sender) != 0) {
        g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED,
            "Only the session tray host can activate an embedded icon");
        return;
    }
    int x, y, number;
    if (g_str_equal(name, "Scroll")) {
        int delta, a, b;
        const char *axis;
        Window r, child;
        unsigned int mask;
        g_variant_get(args, "(i&s)", &delta, &axis);
        XQueryPointer(display, root, &r, &child, &x, &y, &a, &b, &mask);
        number = g_str_equal(axis, "horizontal") ? (delta < 0 ? 6 : 7) : (delta > 0 ? 4 : 5);
    } else {
        g_variant_get(args, "(ii)", &x, &y);
        number = g_str_equal(name, "Activate") ? 1 : g_str_equal(name, "SecondaryActivate") ? 2 : 3;
    }
    button(icon, number, x, y);
    g_dbus_method_invocation_return_value(call, NULL);
}

static void release_icon(gpointer data) {
    Icon *icon = data;
    if (icon->refresh) g_source_remove(icon->refresh);
    if (icon->park) g_source_remove(icon->park);
    if (icon->watch) g_bus_unwatch_name(icon->watch);
    if (icon->registration) g_dbus_connection_unregister_object(icon->bus, icon->registration);
    if (icon->bus) {
        g_dbus_connection_close_sync(icon->bus, NULL, NULL);
        g_object_unref(icon->bus);
    }
    if (icon->damage) XDamageDestroy(display, icon->damage);
    /* Clients may still be alive when the manager loses the selection. */
    Window r, parent, *children = NULL;
    unsigned count;
    if (icon->socket && XQueryTree(display, icon->window, &r, &parent, &children, &count) && parent == icon->socket) {
        XUnmapWindow(display, icon->window);
        XReparentWindow(display, icon->window, root, 0, 0);
        XRemoveFromSaveSet(display, icon->window);
    }
    if (children) XFree(children);
    if (icon->socket) XDestroyWindow(display, icon->socket);
    if (icon->colors) XFreeColormap(display, icon->colors);
    g_clear_pointer(&icon->pixels, g_bytes_unref);
    g_free(icon->title);
    g_free(icon->id);
    g_free(icon->host);
    g_free(icon);
}

static void watcher_ready(GDBusConnection *bus, const char *name, const char *owner, gpointer data) {
    (void)name;
    Icon *icon = data;
    g_free(icon->host);
    icon->host = g_strdup(owner);
    g_dbus_connection_call(bus, owner, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
        g_variant_new("(s)", ITEM_PATH), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, NULL, NULL);
}

static void dock(Window window, Time when) {
    XWindowAttributes attr;
    if (window == manager || g_hash_table_contains(icons, (gpointer)(guintptr)window)
        || !XGetWindowAttributes(display, window, &attr) || attr.class != InputOutput) return;
    Icon *icon = g_new0(Icon, 1);
    icon->window = window;
    icon->id = g_strdup_printf("xembed-%lx", window);
    read_title(icon);
    icon->colors = XCreateColormap(display, root, attr.visual, AllocNone);
    XSetWindowAttributes values = { .override_redirect = True, .colormap = icon->colors,
        .background_pixel = 0, .border_pixel = 0, .event_mask = SubstructureRedirectMask | SubstructureNotifyMask };
    icon->socket = XCreateWindow(display, root, -2*ICON_SIZE, -2*ICON_SIZE, ICON_SIZE, ICON_SIZE, 0,
        attr.depth, InputOutput, attr.visual, CWOverrideRedirect|CWColormap|CWBackPixel|CWBorderPixel|CWEventMask, &values);
    unsigned long opacity = 0;
    XChangeProperty(display, icon->socket, XInternAtom(display, "_NET_WM_WINDOW_OPACITY", False),
        XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&opacity, 1);
    XShapeCombineRectangles(display, icon->socket, ShapeInput, 0, 0, NULL, 0, ShapeSet, Unsorted);
    XSelectInput(display, window, StructureNotifyMask | PropertyChangeMask);
    XAddToSaveSet(display, window);
    XReparentWindow(display, window, icon->socket, 0, 0);
    XResizeWindow(display, window, ICON_SIZE, ICON_SIZE);
    XMapWindow(display, icon->socket);
    XCompositeRedirectWindow(display, window, CompositeRedirectAutomatic);
    icon->damage = XDamageCreate(display, window, XDamageReportNonEmpty);
    XClientMessageEvent embed = { .type = ClientMessage, .display = display, .window = window,
        .message_type = xembed, .format = 32, .data.l = { when, 0, 0, icon->socket, 0 } };
    XSendEvent(display, window, False, NoEventMask, (XEvent *)&embed);
    read_mapped(icon);
    XFlush(display);
    GError *error = NULL;
    icon->bus = g_dbus_connection_new_for_address_sync(bus_address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &error);
    static const GDBusInterfaceVTable vtable = { .method_call = method, .get_property = property };
    if (icon->bus) {
        g_dbus_connection_set_exit_on_close(icon->bus, FALSE);
        icon->registration = g_dbus_connection_register_object(icon->bus, ITEM_PATH, info->interfaces[0],
            &vtable, icon, NULL, &error);
    }
    if (error) {
        g_warning("Could not publish XEmbed icon: %s", error->message);
        g_error_free(error);
        release_icon(icon);
        return;
    }
    g_hash_table_insert(icons, (gpointer)(guintptr)window, icon);
    icon->watch = g_bus_watch_name_on_connection(icon->bus, WATCHER, G_BUS_NAME_WATCHER_FLAGS_NONE,
        watcher_ready, NULL, icon, NULL);
}

static void handle(XEvent *e) {
    if (e->type == ClientMessage && e->xclient.window == manager && e->xclient.message_type == opcode
        && e->xclient.format == 32 && e->xclient.data.l[1] == 0) {
        dock(e->xclient.data.l[2], e->xclient.data.l[0]);
        return;
    }
    if (e->type == SelectionClear && e->xselectionclear.selection == selection) {
        g_main_loop_quit(loop);
        return;
    }
    if (e->type == damage_event + XDamageNotify) {
        XDamageNotifyEvent *damage = (XDamageNotifyEvent *)e;
        Icon *icon = g_hash_table_lookup(icons, (gpointer)(guintptr)damage->drawable);
        if (icon) {
            timestamp = damage->timestamp;
            XDamageSubtract(display, icon->damage, None, None);
            schedule(icon);
        }
        return;
    }
    Window id = e->type == ReparentNotify ? e->xreparent.window :
        e->type == DestroyNotify ? e->xdestroywindow.window :
        e->type == ConfigureRequest ? e->xconfigurerequest.window :
        e->type == MapRequest ? e->xmaprequest.window : e->xany.window;
    Icon *icon = g_hash_table_lookup(icons, (gpointer)(guintptr)id);
    if (!icon) return;
    if (e->type == DestroyNotify || (e->type == ReparentNotify && e->xreparent.parent != icon->socket))
        g_hash_table_remove(icons, (gpointer)(guintptr)id);
    else if (e->type == PropertyNotify) {
        timestamp = e->xproperty.time;
        if (e->xproperty.atom == embed_info) read_mapped(icon);
        if (e->xproperty.atom == title_atom || e->xproperty.atom == XA_WM_NAME) read_title(icon);
    } else if (e->type == MapRequest) read_mapped(icon);
    else if (e->type == ConfigureRequest) {
        XMoveResizeWindow(display, icon->window, 0, 0, ICON_SIZE, ICON_SIZE);
        schedule(icon);
    } else if (e->type == MapNotify) schedule(icon);
}

static gboolean pending(GSource *source, gint *timeout) {
    (void)source;
    *timeout = -1;
    return XPending(display) != 0;
}
static gboolean ready(GSource *source) { (void)source; return XPending(display) != 0; }
static gboolean dispatch(GSource *source, GSourceFunc cb, gpointer data) {
    (void)source; (void)cb; (void)data;
    while (XPending(display)) { XEvent e; XNextEvent(display, &e); handle(&e); }
    return G_SOURCE_CONTINUE;
}
static gboolean stop(gpointer data) { (void)data; g_main_loop_quit(loop); return G_SOURCE_REMOVE; }

int main(void) {
    const char *input = g_getenv("STILLO_TRAY_INPUT_FD");
    guint64 fd;
    if (input && g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0 &&
        g_ascii_string_to_unsigned(input, 10, 3, G_MAXINT, &fd, NULL)) {
        int type;
        socklen_t len = sizeof(type);
        if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_DGRAM)
            compositor_input = (int)fd;
    }
    display = XOpenDisplay(NULL);
    if (!display) return 0;
    XSetErrorHandler(record_error);
    int event, error;
    if (!XDamageQueryExtension(display, &damage_event, &error)
        || !XCompositeQueryExtension(display, &event, &error)) return 0;
    int major, minor;
    have_xtest = XTestQueryExtension(display, &event, &error, &major, &minor);
    int screen = DefaultScreen(display);
    root = RootWindow(display, screen);
    char *selection_name = g_strdup_printf("_NET_SYSTEM_TRAY_S%d", screen);
    selection = XInternAtom(display, selection_name, False);
    g_free(selection_name);
    opcode = XInternAtom(display, "_NET_SYSTEM_TRAY_OPCODE", False);
    xembed = XInternAtom(display, "_XEMBED", False);
    embed_info = XInternAtom(display, "_XEMBED_INFO", False);
    title_atom = XInternAtom(display, "_NET_WM_NAME", False);
    bus_address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus_address) return 1;
    manager = XCreateSimpleWindow(display, root, -1, -1, 1, 1, 0, 0, 0);
    XSelectInput(display, manager, PropertyChangeMask);
    unsigned long size = ICON_SIZE, orientation = 0;
    XChangeProperty(display, manager, XInternAtom(display, "_NET_SYSTEM_TRAY_ICON_SIZE", False),
        XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&size, 1);
    XEvent property_event;
    XWindowEvent(display, manager, PropertyChangeMask, &property_event);
    timestamp = property_event.xproperty.time;
    XVisualInfo visual;
    VisualID visual_id = XVisualIDFromVisual(DefaultVisual(display, screen));
    if (XMatchVisualInfo(display, screen, 32, TrueColor, &visual)) visual_id = visual.visualid;
    XChangeProperty(display, manager, XInternAtom(display, "_NET_SYSTEM_TRAY_VISUAL", False),
        XA_VISUALID, 32, PropModeReplace, (unsigned char *)&visual_id, 1);
    XChangeProperty(display, manager, XInternAtom(display, "_NET_SYSTEM_TRAY_ORIENTATION", False),
        XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&orientation, 1);
    XGrabServer(display);
    if (XGetSelectionOwner(display, selection) == None) XSetSelectionOwner(display, selection, manager, timestamp);
    gboolean acquired = XGetSelectionOwner(display, selection) == manager;
    XUngrabServer(display);
    if (!acquired) { XCloseDisplay(display); g_free(bus_address); return 0; }
    XClientMessageEvent announcement = { .type = ClientMessage, .display = display, .window = root,
        .message_type = XInternAtom(display, "MANAGER", False), .format = 32,
        .data.l = { timestamp, selection, manager, 0, 0 } };
    XSendEvent(display, root, False, StructureNotifyMask, (XEvent *)&announcement);
    XFlush(display);
    guint presence = 0;
    if (g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") == 0)
        presence = g_bus_own_name(G_BUS_TYPE_SESSION, "org.stillo.XwaylandTray", G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
            NULL, NULL, NULL, NULL, NULL);
    info = g_dbus_node_info_new_for_xml(xml, NULL);
    icons = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, release_icon);
    loop = g_main_loop_new(NULL, FALSE);
    static GSourceFuncs funcs = { .prepare = pending, .check = ready, .dispatch = dispatch };
    GSource *source = g_source_new(&funcs, sizeof(GSource));
    g_source_add_unix_fd(source, ConnectionNumber(display), G_IO_IN);
    g_source_attach(source, NULL);
    g_unix_signal_add(SIGTERM, stop, NULL);
    g_unix_signal_add(SIGINT, stop, NULL);
    g_main_loop_run(loop);
    g_source_destroy(source);
    g_source_unref(source);
    g_hash_table_unref(icons);
    if (presence) g_bus_unown_name(presence);
    g_main_loop_unref(loop);
    g_dbus_node_info_unref(info);
    g_free(bus_address);
    XCloseDisplay(display);
    return 0;
}
