#include "tasks.h"
#include "../core/app-profile.h"

#include <string.h>
#include <gdk/gdkx.h>
#include <gdk/gdkwayland.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

typedef struct {
    FgTasksChanged changed;
    gpointer data;
} Watcher;

static GPtrArray *tasks;
static GArray *watchers;
static guint64 focus_counter;
static guint notify_source;
static gboolean started;

static void task_free(gpointer data) {
    FgTask *task = data;
    g_free(task->app_id);
    g_free(task->instance);
    g_free(task->title);
    g_free(task->profile_app);
    g_free(task->profile);
    g_free(task);
}

static gboolean emit_changed(gpointer unused) {
    (void)unused;
    notify_source = 0;
    /* Watchers may unwatch while running. Copy the list first. */
    g_autoptr(GArray) copy = g_array_copy(watchers);
    for (guint i = 0; i < copy->len; i++) {
        Watcher *w = &g_array_index(copy, Watcher, i);
        w->changed(w->data);
    }
    return G_SOURCE_REMOVE;
}

static void changed(void) {
    /* Batch bursts of protocol or property events into one dock update. */
    if (!notify_source) notify_source = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, emit_changed, NULL, NULL);
}

static void mark_active(FgTask *task, gboolean active) {
    if (active && !task->active) task->focus_order = ++focus_counter;
    task->active = active;
}

GPtrArray *fg_tasks_list(void) {
    GPtrArray *list = g_ptr_array_new();
    for (guint i = 0; tasks && i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        if (task->ready) g_ptr_array_add(list, task);
    }
    return list;
}

void fg_tasks_watch(FgTasksChanged callback, gpointer data) {
    Watcher w = {callback, data};
    g_array_append_val(watchers, w);
}

void fg_tasks_unwatch(FgTasksChanged callback, gpointer data) {
    for (guint i = 0; i < watchers->len; i++) {
        Watcher *w = &g_array_index(watchers, Watcher, i);
        if (w->changed == callback && w->data == data) {
            g_array_remove_index(watchers, i);
            return;
        }
    }
}

/* value is "<desktop id>:<profile>", as STILLO_APP_PROFILE holds it. */
static void set_profile(FgTask *task, const char *value) {
    g_clear_pointer(&task->profile_app, g_free);
    g_clear_pointer(&task->profile, g_free);
    const char *colon = value ? strchr(value, ':') : NULL;
    if (!colon || colon == value || !colon[1]) return;
    task->profile_app = g_strndup(value, colon - value);
    task->profile = g_strdup(colon + 1);
}

static gboolean is_x11(void) {
    return GDK_IS_X11_DISPLAY(gdk_display_get_default());
}

/* ---------------------------------------------------------------- Wayland */

static struct zwlr_foreign_toplevel_manager_v1 *manager;

static FgTask *task_for_handle(gpointer handle) {
    for (guint i = 0; i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        if (task->handle == handle) return task;
    }
    return NULL;
}

static void wl_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *title) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (!task) return;
    g_free(task->title);
    task->title = g_utf8_make_valid(title, -1);
}

static void wl_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *app_id) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (!task) return;
    g_free(task->app_id);
    const char *mark = strstr(app_id, FG_APP_PROFILE_MARK);
    task->app_id = mark ? g_strndup(app_id, mark - app_id) : g_strdup(app_id);
    set_profile(task, mark ? mark + strlen(FG_APP_PROFILE_MARK) : NULL);
}

static GdkMonitor *monitor_for_output(struct wl_output *output) {
    GdkDisplay *display = gdk_display_get_default();
    for (int i = 0; i < gdk_display_get_n_monitors(display); i++) {
        GdkMonitor *monitor = gdk_display_get_monitor(display, i);
        if (gdk_wayland_monitor_get_wl_output(monitor) == output) return monitor;
    }
    return NULL;
}

static void wl_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_output *output) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (task) task->monitor = monitor_for_output(output);
}

static void wl_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_output *output) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (task && task->monitor == monitor_for_output(output)) task->monitor = NULL;
}

static void wl_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_array *state) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (!task) return;
    gboolean minimized = FALSE, active = FALSE;
    uint32_t *entry;
    wl_array_for_each(entry, state) {
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) minimized = TRUE;
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) active = TRUE;
    }
    task->minimized = minimized;
    mark_active(task, active);
}

static void wl_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (!task) return;
    task->ready = TRUE;
    changed();
}

static void wl_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)data;
    FgTask *task = task_for_handle(handle);
    if (task) g_ptr_array_remove(tasks, task);
    zwlr_foreign_toplevel_handle_v1_destroy(handle);
    changed();
}

static void wl_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle,
                      struct zwlr_foreign_toplevel_handle_v1 *parent) {
    (void)data; (void)handle; (void)parent;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener handle_listener = {
    .title = wl_title, .app_id = wl_app_id, .output_enter = wl_output_enter,
    .output_leave = wl_output_leave, .state = wl_state, .done = wl_done, .closed = wl_closed,
    .parent = wl_parent,
};

static void wl_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                        struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)data; (void)m;
    FgTask *task = g_new0(FgTask, 1);
    task->handle = handle;
    task->focus_order = 0;
    g_ptr_array_add(tasks, task);
    zwlr_foreign_toplevel_handle_v1_add_listener(handle, &handle_listener, NULL);
}

static void wl_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m) {
    (void)data;
    zwlr_foreign_toplevel_manager_v1_destroy(m);
    if (m == manager) manager = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = {
    .toplevel = wl_toplevel, .finished = wl_finished,
};

static void wl_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface,
                      uint32_t version) {
    (void)data;
    if (manager || strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) != 0) return;
    manager = wl_registry_bind(registry, name, &zwlr_foreign_toplevel_manager_v1_interface, MIN(version, 3));
    zwlr_foreign_toplevel_manager_v1_add_listener(manager, &manager_listener, NULL);
}

static void wl_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {wl_global, wl_global_remove};

static void wayland_start(GdkDisplay *display) {
    struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
    struct wl_registry *registry = wl_display_get_registry(wl);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    /* GDK dispatches the default queue, so later events arrive from the main loop. */
    wl_display_roundtrip(wl);
    if (!manager) g_message("Stillo dock: the compositor does not publish application windows");
}

/* -------------------------------------------------------------------- X11 */

enum { CLIENT_LIST, ACTIVE, NAME, UTF8, STATE, HIDDEN, SKIP, TYPE, NORMAL, DIALOG, CLOSE,
       CHANGE_STATE, ICON_GEOMETRY, GTK_ID, PID, ATOM_COUNT };
static Atom atoms[ATOM_COUNT];
static Display *xdisplay;
static Window xroot;

static unsigned char *x_property(Window w, Atom property, Atom type, unsigned long *count) {
    Atom actual;
    int format;
    unsigned long n = 0, after;
    unsigned char *value = NULL;
    *count = 0;
    gdk_x11_display_error_trap_push(gdk_display_get_default());
    int status = XGetWindowProperty(xdisplay, w, property, 0, 1024, False, type, &actual, &format, &n, &after, &value);
    gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
    if (status != Success || !value || actual == None) {
        if (value) XFree(value);
        return NULL;
    }
    *count = n;
    return value;
}

static gboolean x_has_atom(Window w, Atom property, Atom wanted) {
    unsigned long n;
    Atom *list = (Atom *)x_property(w, property, XA_ATOM, &n);
    gboolean found = FALSE;
    for (unsigned long i = 0; list && i < n; i++) found |= list[i] == wanted;
    if (list) XFree(list);
    return found;
}

static gboolean x_listed(Window w) {
    unsigned long n;
    Atom *types = (Atom *)x_property(w, atoms[TYPE], XA_ATOM, &n);
    gboolean normal = !types || n == 0;
    for (unsigned long i = 0; types && i < n; i++) normal |= types[i] == atoms[NORMAL];
    if (types) XFree(types);
    if (!normal || x_has_atom(w, atoms[STATE], atoms[SKIP])) return FALSE;
    Window transient = None;
    gdk_x11_display_error_trap_push(gdk_display_get_default());
    XGetTransientForHint(xdisplay, w, &transient);
    gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
    return transient == None || transient == xroot;
}

static void x_read_title(FgTask *task) {
    Window w = (Window)GPOINTER_TO_SIZE(task->handle);
    unsigned long n;
    char *name = (char *)x_property(w, atoms[NAME], atoms[UTF8], &n);
    g_free(task->title);
    if (name) {
        task->title = g_utf8_make_valid(name, (gssize)n);
        XFree(name);
        return;
    }
    char *legacy = (char *)x_property(w, XA_WM_NAME, AnyPropertyType, &n);
    task->title = legacy ? g_utf8_make_valid(legacy, (gssize)n) : g_strdup("");
    if (legacy) XFree(legacy);
}

static void x_read_class(FgTask *task) {
    Window w = (Window)GPOINTER_TO_SIZE(task->handle);
    unsigned long n;
    g_clear_pointer(&task->app_id, g_free);
    g_clear_pointer(&task->instance, g_free);
    char *gtk = (char *)x_property(w, atoms[GTK_ID], atoms[UTF8], &n);
    if (gtk) {
        task->app_id = g_strndup(gtk, n);
        XFree(gtk);
    }
    XClassHint hint = {0};
    gdk_x11_display_error_trap_push(gdk_display_get_default());
    Status ok = XGetClassHint(xdisplay, w, &hint);
    gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
    if (ok) {
        if (!task->app_id && hint.res_class) task->app_id = g_strdup(hint.res_class);
        if (hint.res_name) task->instance = g_strdup(hint.res_name);
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
}

static void x_read_profile(FgTask *task) {
    unsigned long n;
    unsigned long *pid = (unsigned long *)x_property((Window)GPOINTER_TO_SIZE(task->handle), atoms[PID], XA_CARDINAL, &n);
    char value[256];
    gboolean found = pid && n && fg_app_profile_of_pid((pid_t)pid[0], value, sizeof value);
    if (pid) XFree(pid);
    set_profile(task, found ? value : NULL);
}

static void x_read_geometry(FgTask *task) {
    Window w = (Window)GPOINTER_TO_SIZE(task->handle), child;
    XWindowAttributes attributes;
    int x, y;
    gdk_x11_display_error_trap_push(gdk_display_get_default());
    gboolean ok = XGetWindowAttributes(xdisplay, w, &attributes) &&
                  XTranslateCoordinates(xdisplay, w, xroot, 0, 0, &x, &y, &child);
    gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
    if (!ok) return;
    int scale = gdk_monitor_get_scale_factor(gdk_display_get_primary_monitor(gdk_display_get_default())
                                             ? gdk_display_get_primary_monitor(gdk_display_get_default())
                                             : gdk_display_get_monitor(gdk_display_get_default(), 0));
    scale = MAX(1, scale);
    task->monitor = gdk_display_get_monitor_at_point(gdk_display_get_default(),
        (x + attributes.width / 2) / scale, (y + attributes.height / 2) / scale);
}

static void x_read_state(FgTask *task) {
    task->minimized = x_has_atom((Window)GPOINTER_TO_SIZE(task->handle), atoms[STATE], atoms[HIDDEN]);
}

static void x_read_active(void) {
    unsigned long n;
    Window *active = (Window *)x_property(xroot, atoms[ACTIVE], XA_WINDOW, &n);
    Window focused = active && n ? active[0] : None;
    if (active) XFree(active);
    for (guint i = 0; i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        mark_active(task, (Window)GPOINTER_TO_SIZE(task->handle) == focused);
    }
}

static void x_read_clients(void) {
    unsigned long n;
    Window *ids = (Window *)x_property(xroot, atoms[CLIENT_LIST], XA_WINDOW, &n);
    GHashTable *present = g_hash_table_new(NULL, NULL);
    for (unsigned long i = 0; ids && i < n; i++) {
        gpointer key = GSIZE_TO_POINTER(ids[i]);
        g_hash_table_add(present, key);
        if (task_for_handle(key)) continue;
        if (!x_listed(ids[i])) continue;
        GdkWindow *own = gdk_x11_window_lookup_for_display(gdk_display_get_default(), ids[i]);
        if (own) continue; /* the shell's own dialogs */
        FgTask *task = g_new0(FgTask, 1);
        task->handle = key;
        gdk_x11_display_error_trap_push(gdk_display_get_default());
        XSelectInput(xdisplay, ids[i], PropertyChangeMask | StructureNotifyMask);
        gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
        x_read_title(task);
        x_read_class(task);
        x_read_profile(task);
        x_read_state(task);
        x_read_geometry(task);
        task->ready = TRUE;
        g_ptr_array_add(tasks, task);
    }
    for (guint i = tasks->len; i-- > 0;) {
        FgTask *task = g_ptr_array_index(tasks, i);
        if (!g_hash_table_contains(present, task->handle)) g_ptr_array_remove_index(tasks, i);
    }
    g_hash_table_unref(present);
    if (ids) XFree(ids);
    x_read_active();
    changed();
}

static GdkFilterReturn x_filter(GdkXEvent *native, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    XEvent *e = native;
    if (e->type == PropertyNotify) {
        Window w = e->xproperty.window;
        Atom a = e->xproperty.atom;
        if (w == xroot) {
            if (a == atoms[CLIENT_LIST]) x_read_clients();
            else if (a == atoms[ACTIVE]) { x_read_active(); changed(); }
            return GDK_FILTER_CONTINUE;
        }
        FgTask *task = task_for_handle(GSIZE_TO_POINTER(w));
        if (!task) return GDK_FILTER_CONTINUE;
        if (a == atoms[NAME] || a == XA_WM_NAME) x_read_title(task);
        else if (a == atoms[STATE]) x_read_state(task);
        else if (a == XA_WM_CLASS || a == atoms[GTK_ID]) x_read_class(task);
        else return GDK_FILTER_CONTINUE;
        changed();
    } else if (e->type == ConfigureNotify) {
        FgTask *task = task_for_handle(GSIZE_TO_POINTER(e->xconfigure.window));
        if (task) {
            GdkMonitor *before = task->monitor;
            x_read_geometry(task);
            if (before != task->monitor) changed();
        }
    }
    return GDK_FILTER_CONTINUE;
}

static void x11_start(GdkDisplay *display) {
    xdisplay = GDK_DISPLAY_XDISPLAY(display);
    xroot = DefaultRootWindow(xdisplay);
    char *names[ATOM_COUNT] = {"_NET_CLIENT_LIST", "_NET_ACTIVE_WINDOW", "_NET_WM_NAME", "UTF8_STRING",
        "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_WINDOW_TYPE",
        "_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_CLOSE_WINDOW", "WM_CHANGE_STATE",
        "_NET_WM_ICON_GEOMETRY", "_GTK_APPLICATION_ID", "_NET_WM_PID"};
    XInternAtoms(xdisplay, names, ATOM_COUNT, False, atoms);
    GdkWindow *root = gdk_get_default_root_window();
    gdk_window_set_events(root, gdk_window_get_events(root) | GDK_PROPERTY_CHANGE_MASK);
    gdk_window_add_filter(NULL, x_filter, NULL);
    x_read_clients();
}

static void x_message(Window w, Atom type, long a, long b) {
    XEvent e = {0};
    e.xclient.type = ClientMessage;
    e.xclient.window = w;
    e.xclient.message_type = type;
    e.xclient.format = 32;
    e.xclient.data.l[0] = a;
    e.xclient.data.l[1] = b;
    gdk_x11_display_error_trap_push(gdk_display_get_default());
    XSendEvent(xdisplay, xroot, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(xdisplay);
    gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
}

/* ----------------------------------------------------------------- Common */

void fg_tasks_init(void) {
    if (started) return;
    started = TRUE;
    tasks = g_ptr_array_new_with_free_func(task_free);
    watchers = g_array_new(FALSE, FALSE, sizeof(Watcher));
    GdkDisplay *display = gdk_display_get_default();
    if (GDK_IS_X11_DISPLAY(display)) x11_start(display);
    else if (GDK_IS_WAYLAND_DISPLAY(display)) wayland_start(display);
}

static gboolean task_alive(FgTask *task) {
    return task && tasks && g_ptr_array_find(tasks, task, NULL);
}

void fg_task_activate(FgTask *task) {
    if (!task_alive(task)) return;
    if (is_x11()) {
        guint32 time = gtk_get_current_event_time();
        if (!time) time = gdk_x11_get_server_time(gdk_get_default_root_window());
        /* Source 2 marks a pager or dock request, which the window manager honours. */
        x_message((Window)GPOINTER_TO_SIZE(task->handle), atoms[ACTIVE], 2, time);
    } else {
        GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
        struct wl_seat *wl_seat = seat ? gdk_wayland_seat_get_wl_seat(seat) : NULL;
        if (wl_seat) zwlr_foreign_toplevel_handle_v1_activate(task->handle, wl_seat);
    }
}

void fg_task_minimize(FgTask *task) {
    if (!task_alive(task)) return;
    if (is_x11()) x_message((Window)GPOINTER_TO_SIZE(task->handle), atoms[CHANGE_STATE], IconicState, 0);
    else zwlr_foreign_toplevel_handle_v1_set_minimized(task->handle);
}

void fg_task_close(FgTask *task) {
    if (!task_alive(task)) return;
    if (is_x11()) {
        guint32 time = gtk_get_current_event_time();
        x_message((Window)GPOINTER_TO_SIZE(task->handle), atoms[CLOSE], time, 2);
    } else {
        zwlr_foreign_toplevel_handle_v1_close(task->handle);
    }
}

void fg_task_set_icon_geometry(FgTask *task, GtkWidget *icon) {
    if (!task_alive(task) || !gtk_widget_get_realized(icon)) return;
    GtkWidget *top = gtk_widget_get_toplevel(icon);
    GdkWindow *window = gtk_widget_get_window(top);
    if (!window) return;
    GtkAllocation size;
    gtk_widget_get_allocation(icon, &size);
    int x = 0, y = 0;
    if (!gtk_widget_translate_coordinates(icon, top, 0, 0, &x, &y)) return;
    if (is_x11()) {
        int ox, oy, scale = gtk_widget_get_scale_factor(icon);
        gdk_window_get_origin(window, &ox, &oy);
        long geometry[4] = {(ox + x) * scale, (oy + y) * scale, size.width * scale, size.height * scale};
        gdk_x11_display_error_trap_push(gdk_display_get_default());
        XChangeProperty(xdisplay, (Window)GPOINTER_TO_SIZE(task->handle), atoms[ICON_GEOMETRY], XA_CARDINAL, 32,
                        PropModeReplace, (unsigned char *)geometry, 4);
        gdk_x11_display_error_trap_pop_ignored(gdk_display_get_default());
    } else {
        struct wl_surface *surface = gdk_wayland_window_get_wl_surface(window);
        if (surface) zwlr_foreign_toplevel_handle_v1_set_rectangle(task->handle, surface, x, y, size.width, size.height);
    }
}
