/* Desktop interoperability: drag and drop between clients and output capture for screen sharing. */
#define _DEFAULT_SOURCE /* readlink */
#include "internal.h"
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include "stillo-window-list-v1-protocol.h"
#include "stillo-agent-input-v1-protocol.h"
#include <linux/input-event-codes.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#ifndef STILLO_BINDIR
#define STILLO_BINDIR "/usr/bin"
#endif

static struct {
    struct Desktop *desktop;
    struct wlr_scene_tree *icons;
    struct wl_listener request_drag, start_drag, motion, absolute;
} interop;

static void request_drag(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_seat_request_start_drag_event *e = data;
    struct Desktop *d = interop.desktop;
    /* Only the client that holds the implicit grab of the pressed button may start a drag. */
    if (!d->locked && wlr_seat_validate_pointer_grab_serial(d->seat, e->origin, e->serial))
        wlr_seat_start_pointer_drag(d->seat, e->drag, e->serial);
    else if (e->drag->source)
        wlr_data_source_destroy(e->drag->source);
}

static void follow_cursor(void) {
    struct Desktop *d = interop.desktop;
    wlr_scene_node_set_position(&interop.icons->node, (int)d->cursor->x, (int)d->cursor->y);
    wlr_scene_node_raise_to_top(&interop.icons->node);
}

static void start_drag(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_drag *drag = data;
    if (drag->icon) wlr_scene_drag_icon_create(interop.icons, drag->icon);
    follow_cursor();
}

static void moved(struct wl_listener *listener, void *data) {
    (void)listener;
    (void)data;
    if (interop.desktop->seat->drag) follow_cursor();
}

/* stillo-window-list-v1: stillo-screenshot asks where the visible windows are, to offer them for capture. */
static struct wl_global *window_list;

static void list_windows(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    struct Desktop *d = interop.desktop;
    struct Window *w;
    wl_list_for_each(w, &d->views, link) {  /* the front of the list is the top of the stack */
        if (!w->mapped || w->minimized || !fg_wl_on_workspace(w) || (w->x11 && w->x11->override_redirect)) continue;
        FgRect box = fg_wl_geometry(w);
        const char *title = w->xdg ? w->xdg->title : w->x11->title;
        const char *app = w->xdg ? w->xdg->app_id : w->x11->class;
        stillo_window_list_v1_send_window(resource, box.x, box.y, box.width, box.height, d->focused == w,
                                          title ? title : "", app ? app : "");
    }
    stillo_window_list_v1_send_pointer(resource, (int32_t)d->cursor->x, (int32_t)d->cursor->y);
    stillo_window_list_v1_send_done(resource);
}

static void list_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct stillo_window_list_v1_interface list_impl = {list_windows, list_destroy};

static void bind_window_list(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &stillo_window_list_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &list_impl, NULL, NULL);
}

/* stillo-agent-input-v1: the agent overlay's desktop control. The agent asks the person before each action
 * and checks its own access rules; the compositor's part is to offer this only to the stillo-agent program. */
static struct wl_global *agent_input;

static bool is_agent(const struct wl_client *client) {
    pid_t pid = 0;
    wl_client_get_credentials((struct wl_client *)client, &pid, NULL, NULL);
    if (pid <= 0) return false;
    char link[64], exe[4096];
    snprintf(link, sizeof(link), "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(link, exe, sizeof(exe) - 1);
    if (n <= 0) return false;
    exe[n] = '\0';
    const char *lab = getenv("STILLO_AGENT_INPUT_EXE"); /* a lab's own build of stillo-agent */
    return strcmp(exe, STILLO_BINDIR "/stillo-agent") == 0 || (lab && *lab && strcmp(exe, lab) == 0);
}

static bool global_visible(const struct wl_client *client, const struct wl_global *global, void *data) {
    (void)data;
    return fg_wl_text_input_visible(client, global) && fg_wl_global_keys_visible(client, global) &&
           (global != agent_input || is_agent(client));
}

static void agent_query(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    struct Window *w = interop.desktop->focused;
    const char *app = !w ? "" : w->xdg ? w->xdg->app_id : w->x11 ? w->x11->class : "";
    stillo_agent_input_v1_send_focused(resource, app ? app : "");
}

static void agent_click(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y, uint32_t which) {
    (void)client;
    (void)resource;
    struct Desktop *d = interop.desktop;
    if (d->locked) return;
    uint32_t code = which == 3 ? BTN_RIGHT : which == 2 ? BTN_MIDDLE : BTN_LEFT;
    fg_wl_test_pointer(d, x, y);
    fg_wl_virtual_button(d, code, true);
    fg_wl_virtual_button(d, code, false);
}

static void agent_type(struct wl_client *client, struct wl_resource *resource, const char *text) {
    (void)client;
    (void)resource;
    struct Desktop *d = interop.desktop;
    if (d->locked) return;
    for (const char *p = text; *p;) {
        gunichar c = g_utf8_get_char_validated(p, -1);
        if (c == (gunichar)-1 || c == (gunichar)-2) break;
        p = g_utf8_next_char(p);
        xkb_keysym_t sym = c == '\n' ? XKB_KEY_Return : c == '\t' ? XKB_KEY_Tab : xkb_utf32_to_keysym(c);
        if (sym == XKB_KEY_NoSymbol) continue;
        if (fg_wl_virtual_keysym(d, sym, true)) fg_wl_virtual_keysym(d, sym, false);
    }
}

static void agent_key(struct wl_client *client, struct wl_resource *resource, const char *combo) {
    (void)client;
    (void)resource;
    struct Desktop *d = interop.desktop;
    if (d->locked) return;
    char **parts = g_strsplit(combo, "+", -1);
    guint n = g_strv_length(parts);
    xkb_keysym_t syms[8];
    guint count = 0;
    for (guint i = 0; i < n && count < G_N_ELEMENTS(syms); i++) {
        const char *name = parts[i];
        const char *mod = g_ascii_strcasecmp(name, "ctrl") == 0 || g_ascii_strcasecmp(name, "control") == 0 ? "Control_L"
                        : g_ascii_strcasecmp(name, "alt") == 0 ? "Alt_L"
                        : g_ascii_strcasecmp(name, "shift") == 0 ? "Shift_L"
                        : g_ascii_strcasecmp(name, "super") == 0 || g_ascii_strcasecmp(name, "meta") == 0 ? "Super_L" : NULL;
        xkb_keysym_t sym = xkb_keysym_from_name(mod ? mod : name, mod ? 0 : XKB_KEYSYM_CASE_INSENSITIVE);
        if (sym != XKB_KEY_NoSymbol) syms[count++] = sym;
    }
    g_strfreev(parts);
    for (guint i = 0; i < count; i++) fg_wl_virtual_keysym(d, syms[i], true);
    for (guint i = count; i-- > 0;) fg_wl_virtual_keysym(d, syms[i], false);
}

static void agent_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct stillo_agent_input_v1_interface agent_impl = {agent_query, agent_click, agent_type, agent_key,
                                                                  agent_destroy};

static void bind_agent_input(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &stillo_agent_input_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!is_agent(client)) {
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "only stillo-agent may control the desktop");
        return;
    }
    wl_resource_set_implementation(r, &agent_impl, NULL, NULL);
}

void fg_wl_interop_init(struct Desktop *d) {
    interop.desktop = d;
    interop.icons = wlr_scene_tree_create(&d->scene->tree);
    watch(&d->seat->events.request_start_drag, &interop.request_drag, request_drag);
    watch(&d->seat->events.start_drag, &interop.start_drag, start_drag);
    /* Registered after fg_wl_setup_input, so the cursor has already moved when these run. */
    watch(&d->cursor->events.motion, &interop.motion, moved);
    watch(&d->cursor->events.motion_absolute, &interop.absolute, moved);
    /* xdg-desktop-portal-wlr captures outputs through these for the ScreenCast portal. */
    wlr_screencopy_manager_v1_create(d->display);
    wlr_export_dmabuf_manager_v1_create(d->display);
    window_list = wl_global_create(d->display, &stillo_window_list_v1_interface, 1, NULL, bind_window_list);
    agent_input = wl_global_create(d->display, &stillo_agent_input_v1_interface, 1, NULL, bind_agent_input);
    wl_display_set_global_filter(d->display, global_visible, NULL);
}

void fg_wl_interop_finish(void) {
    if (!interop.desktop) return;
    wl_list_remove(&interop.request_drag.link);
    wl_list_remove(&interop.start_drag.link);
    wl_list_remove(&interop.motion.link);
    wl_list_remove(&interop.absolute.link);
    if (window_list) wl_global_destroy(window_list);
    if (agent_input) wl_global_destroy(agent_input);
    window_list = NULL;
    interop.desktop = NULL;
}
