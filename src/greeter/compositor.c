/* stillo-greeter-compositor: the small Wayland compositor that shows Stillo's login screen.
 *
 * It runs as greetd's unprivileged greeter user and does as little as it can: it lights the displays, gives
 * every layer-shell surface (one per display, from stillo-greeter) its whole display, passes keyboard and
 * pointer input on, and runs exactly one program, the greeter, exiting with it. It has no shortcuts that start
 * anything, no Xwayland, no clipboard managers (data-control), no screen capture and no output management
 * protocol, so the login screen has no way out but greetd. Ctrl+Alt+F1..F12 still switch virtual terminals,
 * so a text console stays reachable.
 *
 *   stillo-greeter-compositor [--config FILE] [--displays FILE] -- PROGRAM [ARGS...]
 *
 * PROGRAM gets a control socket as fd 3 (STILLO_GREETER_CONTROL_FD) on which it may write one line per
 * request:  layout <xkb layouts> <xkb variants or ->   to change the keyboard layout of every keyboard.
 * See docs/GREETER_SECURITY.md for the design. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>
#if __has_include(<libinput.h>)
#include <libinput.h>
#define HAVE_LIBINPUT 1
#endif

#define MAX_RULES 16

/* One line of displays.conf: what the login screen should do with a connector. */
struct Rule {
    char name[32];
    int width, height, refresh_mhz; /* 0 = preferred mode */
    int x, y;
    bool has_position, disabled, primary;
    float scale; /* 0 = computed from the display's size */
};

struct Server {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct wlr_session *session;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_scene *scene;
    struct wlr_scene_output_layout *scene_layout;
    struct wlr_output_layout *layout;
    struct wlr_scene_tree *layers[4];
    struct wlr_seat *seat;
    struct wlr_cursor *cursor;
    struct wlr_xcursor_manager *xcursors;
    struct wl_list outputs, keyboards, surfaces;
    struct wlr_surface *focus; /* the layer surface that has the keyboard */

    struct wl_listener new_output, new_input, new_layer, new_popup, new_toplevel, new_virtual_keyboard;
    struct wl_listener motion, absolute, button, axis, frame, set_cursor, set_shape;

    char layouts[128], variants[128];
    struct Rule rules[MAX_RULES];
    int rule_count;
    int blank_after; /* seconds; 0 never blanks */
    struct wl_event_source *blank_timer;
    bool blanked;

    pid_t child;
    int status;
    int control;
    struct wl_event_source *control_source;
    char control_buffer[512];
    size_t control_length;
};

struct Output {
    struct Server *server;
    struct wlr_output *output;
    struct wlr_scene_output *scene;
    struct wlr_output_mode *mode; /* the mode it was lit with, for waking from blank */
    int custom_w, custom_h, custom_refresh;
    struct wl_list link;
    struct wl_listener frame, request_state, destroy;
};

struct Keyboard {
    struct Server *server;
    struct wlr_keyboard *keyboard;
    bool is_virtual;
    struct wl_list link;
    struct wl_listener key, modifiers, destroy;
};

struct Layer {
    struct Server *server;
    struct wlr_layer_surface_v1 *surface;
    struct wlr_scene_layer_surface_v1 *scene;
    bool mapped;
    struct wl_list link;
    struct wl_listener map, unmap, commit, destroy;
};

struct Popup {
    struct Server *server;
    struct wlr_xdg_popup *popup;
    bool placed;
    struct wl_listener commit, reposition, destroy;
};

struct Toplevel {
    struct Server *server;
    struct wlr_xdg_toplevel *toplevel;
    struct wlr_scene_tree *tree;
    struct wl_listener commit, map, destroy;
};

static void watch(struct wl_signal *signal, struct wl_listener *listener, wl_notify_func_t notify) {
    listener->notify = notify;
    wl_signal_add(signal, listener);
}

/* ---- configuration ---- */

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
    return s;
}

/* /etc/stillo/greeter.conf is a key file; only a few keys of its [Greeter] group matter here. */
static void read_config(struct Server *s, const char *path) {
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) return;
    char line[512];
    bool in_greeter = false;
    while (fgets(line, sizeof line, f)) {
        char *l = trim(line);
        if (*l == '#' || !*l) continue;
        if (*l == '[') { in_greeter = strcmp(l, "[Greeter]") == 0; continue; }
        char *eq = strchr(l, '=');
        if (!in_greeter || !eq) continue;
        *eq = 0;
        char *key = trim(l), *value = trim(eq + 1);
        if (strcmp(key, "blank-after") == 0) s->blank_after = atoi(value) < 0 ? 0 : atoi(value);
    }
    fclose(f);
}

/* displays.conf lines:  CONNECTOR [mode=WxH[@Hz]] [position=X,Y] [scale=S] [primary] [disabled]  */
static void read_displays(struct Server *s, const char *path) {
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f) && s->rule_count < MAX_RULES) {
        char *l = trim(line);
        if (*l == '#' || !*l) continue;
        struct Rule r = {0};
        char *save = NULL;
        char *word = strtok_r(l, " \t", &save);
        if (!word || strlen(word) >= sizeof r.name) continue;
        strcpy(r.name, word);
        while ((word = strtok_r(NULL, " \t", &save))) {
            double hz = 0;
            if (sscanf(word, "mode=%dx%d@%lf", &r.width, &r.height, &hz) >= 2) r.refresh_mhz = (int)lround(hz * 1000);
            else if (sscanf(word, "position=%d,%d", &r.x, &r.y) == 2) r.has_position = true;
            else if (sscanf(word, "scale=%f", &r.scale) == 1) { if (!(r.scale >= 0.5f && r.scale <= 4)) r.scale = 0; }
            else if (strcmp(word, "disabled") == 0) r.disabled = true;
            else if (strcmp(word, "primary") == 0) r.primary = true;
        }
        if (r.width < 0 || r.height < 0 || r.width > 16384 || r.height > 16384) r.width = r.height = 0;
        if (abs(r.x) > 65535 || abs(r.y) > 65535) r.has_position = false;
        s->rules[s->rule_count++] = r;
    }
    fclose(f);
}

static struct Rule *rule_for(struct Server *s, const char *name) {
    for (int i = 0; i < s->rule_count; i++)
        if (strcmp(s->rules[i].name, name) == 0) return &s->rules[i];
    return NULL;
}

/* ---- keyboards ---- */

static struct xkb_keymap *make_keymap(struct Server *s) {
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return NULL;
    struct xkb_rule_names names = {
        .layout = s->layouts[0] ? s->layouts : NULL,
        .variant = s->variants[0] ? s->variants : NULL,
    };
    struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        wlr_log(WLR_ERROR, "Keyboard layout '%s' (%s) is unknown, using the default", s->layouts, s->variants);
        keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    xkb_context_unref(ctx);
    return keymap;
}

static void apply_keymap(struct Server *s) {
    struct xkb_keymap *keymap = make_keymap(s);
    if (!keymap) return;
    struct Keyboard *k;
    wl_list_for_each(k, &s->keyboards, link)
        if (!k->is_virtual) wlr_keyboard_set_keymap(k->keyboard, keymap);
    xkb_keymap_unref(keymap);
}

static void unblank(struct Server *s);

static void activity(struct Server *s) {
    if (s->blanked) unblank(s);
    if (s->blank_timer && s->blank_after > 0) wl_event_source_timer_update(s->blank_timer, s->blank_after * 1000);
}

static void focus_surface(struct Server *s, struct wlr_surface *surface) {
    s->focus = surface;
    if (!surface) { wlr_seat_keyboard_notify_clear_focus(s->seat); return; }
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
    wlr_seat_keyboard_notify_enter(s->seat, surface, kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0,
                                   kb ? &kb->modifiers : NULL);
}

/* The newest mapped surface that wants the keyboard exclusively, or else any that accepts it. */
static void refocus(struct Server *s) {
    struct Layer *l, *best = NULL;
    wl_list_for_each(l, &s->surfaces, link) {
        if (!l->mapped || !l->surface->current.keyboard_interactive) continue;
        if (!best || (l->surface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
                      best->surface->current.keyboard_interactive != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE))
            best = l;
    }
    struct wlr_surface *want = best ? best->surface->surface : NULL;
    if (want != s->focus) focus_surface(s, want);
}

static void key(struct wl_listener *listener, void *data) {
    struct Keyboard *k = wl_container_of(listener, k, key);
    struct Server *s = k->server;
    struct wlr_keyboard_key_event *e = data;
    bool was_blank = s->blanked;
    activity(s);
    wlr_seat_set_keyboard(s->seat, k->keyboard);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(k->keyboard->xkb_state, e->keycode + 8);
    /* Ctrl+Alt+F1..F12: switch virtual terminal. The one built-in shortcut, for recovery from a text console. */
    if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
        if (e->state == WL_KEYBOARD_KEY_STATE_PRESSED && s->session)
            wlr_session_change_vt(s->session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
        return;
    }
    /* The key that wakes blanked displays is not typed into the password field. */
    if (was_blank && e->state == WL_KEYBOARD_KEY_STATE_PRESSED) return;
    wlr_seat_keyboard_notify_key(s->seat, e->time_msec, e->keycode, e->state);
}

static void modifiers(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *k = wl_container_of(listener, k, modifiers);
    wlr_seat_set_keyboard(k->server->seat, k->keyboard);
    wlr_seat_keyboard_notify_modifiers(k->server->seat, &k->keyboard->modifiers);
}

static void update_capabilities(struct Server *s) {
    wlr_seat_set_capabilities(s->seat, WL_SEAT_CAPABILITY_POINTER |
                                           (wl_list_empty(&s->keyboards) ? 0 : WL_SEAT_CAPABILITY_KEYBOARD));
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *k = wl_container_of(listener, k, destroy);
    struct Server *s = k->server;
    wl_list_remove(&k->link);
    wl_list_remove(&k->key.link);
    wl_list_remove(&k->modifiers.link);
    wl_list_remove(&k->destroy.link);
    if (!wl_list_empty(&s->keyboards)) {
        struct Keyboard *next = wl_container_of(s->keyboards.next, next, link);
        wlr_seat_set_keyboard(s->seat, next->keyboard);
    }
    update_capabilities(s);
    free(k);
}

static void add_keyboard(struct Server *s, struct wlr_keyboard *kb, bool is_virtual) {
    if (!is_virtual) {
        struct xkb_keymap *keymap = make_keymap(s);
        if (!keymap) return;
        bool ok = wlr_keyboard_set_keymap(kb, keymap);
        xkb_keymap_unref(keymap);
        if (!ok) return;
        wlr_keyboard_set_repeat_info(kb, 30, 400);
    }
    struct Keyboard *k = calloc(1, sizeof(*k));
    if (!k) return;
    k->server = s;
    k->keyboard = kb;
    k->is_virtual = is_virtual;
    wl_list_insert(&s->keyboards, &k->link);
    watch(&kb->events.key, &k->key, key);
    watch(&kb->events.modifiers, &k->modifiers, modifiers);
    watch(&kb->base.events.destroy, &k->destroy, keyboard_destroy);
    wlr_seat_set_keyboard(s->seat, kb);
    update_capabilities(s);
}

/* An on-screen keyboard (wvkbd, squeekboard) types through virtual-keyboard-v1 with its own keymap. */
static void new_virtual_keyboard(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_virtual_keyboard);
    struct wlr_virtual_keyboard_v1 *vk = data;
    add_keyboard(s, &vk->keyboard, true);
}

/* ---- pointer ---- */

static struct wlr_surface *surface_at(struct Server *s, double *sx, double *sy) {
    struct wlr_scene_node *node = wlr_scene_node_at(&s->scene->tree.node, s->cursor->x, s->cursor->y, sx, sy);
    if (!node || node->type != WLR_SCENE_NODE_BUFFER) return NULL;
    struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
    return ss ? ss->surface : NULL;
}

static void pointer_moved(struct Server *s, uint32_t time) {
    activity(s);
    struct wlr_surface *held = s->seat->pointer_state.focused_surface;
    double sx, sy;
    if (held && s->seat->pointer_state.button_count) {
        /* While a button is held the surface it was pressed on keeps the pointer. */
        struct wlr_surface *under = surface_at(s, &sx, &sy);
        if (under == held) wlr_seat_pointer_notify_motion(s->seat, time, sx, sy);
        return;
    }
    struct wlr_surface *surface = surface_at(s, &sx, &sy);
    if (surface) {
        wlr_seat_pointer_notify_enter(s->seat, surface, sx, sy);
        wlr_seat_pointer_notify_motion(s->seat, time, sx, sy);
    } else {
        wlr_seat_pointer_notify_clear_focus(s->seat);
        wlr_cursor_set_xcursor(s->cursor, s->xcursors, "default");
    }
}

static void motion(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, motion);
    struct wlr_pointer_motion_event *e = data;
    wlr_cursor_move(s->cursor, &e->pointer->base, e->delta_x, e->delta_y);
    pointer_moved(s, e->time_msec);
}

static void absolute(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, absolute);
    struct wlr_pointer_motion_absolute_event *e = data;
    wlr_cursor_warp_absolute(s->cursor, &e->pointer->base, e->x, e->y);
    pointer_moved(s, e->time_msec);
}

static void button(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, button);
    struct wlr_pointer_button_event *e = data;
    activity(s);
    if (e->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double sx, sy;
        struct wlr_surface *surface = surface_at(s, &sx, &sy);
        struct wlr_layer_surface_v1 *layer = surface ? wlr_layer_surface_v1_try_from_wlr_surface(surface) : NULL;
        /* A click gives the keyboard to the display's surface that was clicked, if it takes the keyboard. */
        if (layer && layer->current.keyboard_interactive && layer->surface != s->focus) focus_surface(s, layer->surface);
    }
    wlr_seat_pointer_notify_button(s->seat, e->time_msec, e->button, e->state);
}

static void axis(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, axis);
    struct wlr_pointer_axis_event *e = data;
    activity(s);
    wlr_seat_pointer_notify_axis(s->seat, e->time_msec, e->orientation, e->delta, e->delta_discrete, e->source,
                                 e->relative_direction);
}

static void frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Server *s = wl_container_of(listener, s, frame);
    wlr_seat_pointer_notify_frame(s->seat);
}

static void set_cursor(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *e = data;
    if (e->seat_client == s->seat->pointer_state.focused_client)
        wlr_cursor_set_surface(s->cursor, e->surface, e->hotspot_x, e->hotspot_y);
}

static void set_shape(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
    if (e->device_type == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER &&
        e->seat_client == s->seat->pointer_state.focused_client)
        wlr_cursor_set_xcursor(s->cursor, s->xcursors, wlr_cursor_shape_v1_name(e->shape));
}

static void new_input(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_input);
    struct wlr_input_device *dev = data;
    if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
        add_keyboard(s, wlr_keyboard_from_input_device(dev), false);
    } else if (dev->type == WLR_INPUT_DEVICE_POINTER) {
#ifdef HAVE_LIBINPUT
        /* Tap to click on touchpads, as most people expect at a login screen. */
        if (wlr_input_device_is_libinput(dev)) {
            struct libinput_device *li = wlr_libinput_get_device_handle(dev);
            if (li && libinput_device_config_tap_get_finger_count(li) > 0)
                libinput_device_config_tap_set_enabled(li, LIBINPUT_CONFIG_TAP_ENABLED);
        }
#endif
        wlr_cursor_attach_input_device(s->cursor, dev);
        struct wlr_pointer *pointer = wlr_pointer_from_input_device(dev);
        struct Output *o;
        if (pointer->output_name) wl_list_for_each(o, &s->outputs, link) {
            if (strcmp(o->output->name, pointer->output_name) == 0) {
                wlr_cursor_map_input_to_output(s->cursor, dev, o->output);
                break;
            }
        }
    }
    update_capabilities(s);
}

/* ---- layer surfaces: the greeter's one surface per display ---- */

static void arrange(struct Server *s) {
    struct Layer *l;
    wl_list_for_each(l, &s->surfaces, link) {
        if (!l->surface->initialized || !l->surface->output) continue;
        struct wlr_box full;
        wlr_output_layout_get_box(s->layout, l->surface->output, &full);
        if (wlr_box_empty(&full)) continue;
        struct wlr_box usable = full;
        wlr_scene_layer_surface_v1_configure(l->scene, &full, &usable);
    }
}

static void layer_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct Layer *l = wl_container_of(listener, l, map);
    l->mapped = true;
    arrange(l->server);
    if (l->surface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)
        focus_surface(l->server, l->surface->surface);
    else if (!l->server->focus) refocus(l->server);
}

static void layer_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct Layer *l = wl_container_of(listener, l, unmap);
    l->mapped = false;
    if (l->server->focus == l->surface->surface) {
        l->server->focus = NULL;
        refocus(l->server);
    }
}

static void layer_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Layer *l = wl_container_of(listener, l, commit);
    struct Server *s = l->server;
    if (l->surface->initial_commit || l->surface->current.committed) {
        enum zwlr_layer_shell_v1_layer layer = l->surface->current.layer;
        if (layer <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) wlr_scene_node_reparent(&l->scene->tree->node, s->layers[layer]);
        arrange(s);
    }
    if (!l->mapped) return;
    /* The greeter moves the login card between displays by switching which surface is exclusive. */
    int mode = l->surface->current.keyboard_interactive;
    if (mode == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE && s->focus != l->surface->surface)
        focus_surface(s, l->surface->surface);
    else if (mode == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE && s->focus == l->surface->surface)
        refocus(s);
}

static void layer_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Layer *l = wl_container_of(listener, l, destroy);
    struct Server *s = l->server;
    if (s->focus == l->surface->surface) s->focus = NULL;
    wl_list_remove(&l->link);
    wl_list_remove(&l->map.link);
    wl_list_remove(&l->unmap.link);
    wl_list_remove(&l->commit.link);
    wl_list_remove(&l->destroy.link);
    free(l);
    refocus(s);
}

static struct wlr_output *output_under_cursor(struct Server *s) {
    struct wlr_output *out = wlr_output_layout_output_at(s->layout, s->cursor->x, s->cursor->y);
    return out ? out : wlr_output_layout_get_center_output(s->layout);
}

static void new_layer(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_layer);
    struct wlr_layer_surface_v1 *surface = data;
    if (!surface->output) surface->output = output_under_cursor(s);
    if (!surface->output) { wlr_layer_surface_v1_destroy(surface); return; }
    struct Layer *l = calloc(1, sizeof(*l));
    if (!l) { wl_client_post_no_memory(wl_resource_get_client(surface->resource)); return; }
    l->server = s;
    l->surface = surface;
    enum zwlr_layer_shell_v1_layer layer = surface->pending.layer;
    l->scene = wlr_scene_layer_surface_v1_create(s->layers[layer <= 3 ? layer : 3], surface);
    if (!l->scene) { free(l); wlr_layer_surface_v1_destroy(surface); return; }
    surface->data = l->scene->tree;
    wl_list_insert(&s->surfaces, &l->link);
    watch(&surface->surface->events.map, &l->map, layer_map);
    watch(&surface->surface->events.unmap, &l->unmap, layer_unmap);
    watch(&surface->surface->events.commit, &l->commit, layer_commit);
    watch(&surface->events.destroy, &l->destroy, layer_destroy);
}

/* ---- menus (xdg popups of layer surfaces) ---- */

static void popup_unconstrain(struct Popup *p) {
    struct wlr_surface *parent = p->popup->parent;
    struct wlr_xdg_surface *root = p->popup->base;
    struct wlr_layer_surface_v1 *layer = NULL;
    while (parent) {
        struct wlr_xdg_surface *up = wlr_xdg_surface_try_from_wlr_surface(parent);
        if (!up) { layer = wlr_layer_surface_v1_try_from_wlr_surface(parent); break; }
        root = up;
        parent = up->role == WLR_XDG_SURFACE_ROLE_POPUP && up->popup ? up->popup->parent : NULL;
    }
    struct wlr_scene_tree *root_tree = layer ? layer->data : root->data;
    struct wlr_output *out = layer ? layer->output : output_under_cursor(p->server);
    if (!root_tree || !out) return;
    int rx = 0, ry = 0;
    wlr_scene_node_coords(&root_tree->node, &rx, &ry);
    struct wlr_box area;
    wlr_output_layout_get_box(p->server->layout, out, &area);
    struct wlr_box box = {area.x - rx, area.y - ry, area.width, area.height};
    wlr_xdg_popup_unconstrain_from_box(p->popup, &box);
}

static void popup_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, commit);
    if (!p->popup->base->initial_commit || p->placed) return;
    /* A layer surface's menu gets its parent after it is created, so place it on its first commit. */
    p->placed = true;
    struct wlr_surface *parent = p->popup->parent;
    struct wlr_xdg_surface *xdg = parent ? wlr_xdg_surface_try_from_wlr_surface(parent) : NULL;
    struct wlr_layer_surface_v1 *layer = parent ? wlr_layer_surface_v1_try_from_wlr_surface(parent) : NULL;
    struct wlr_scene_tree *tree = xdg ? xdg->data : layer ? layer->data : NULL;
    if (tree) {
        p->popup->base->data = wlr_scene_xdg_surface_create(tree, p->popup->base);
        popup_unconstrain(p);
    }
    wlr_xdg_surface_schedule_configure(p->popup->base);
}

static void popup_reposition(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, reposition);
    if (p->placed) popup_unconstrain(p);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Popup *p = wl_container_of(listener, p, destroy);
    wl_list_remove(&p->commit.link);
    wl_list_remove(&p->reposition.link);
    wl_list_remove(&p->destroy.link);
    free(p);
}

static void new_popup(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_popup);
    struct wlr_xdg_popup *popup = data;
    struct Popup *p = calloc(1, sizeof(*p));
    if (!p) { wl_client_post_no_memory(wl_resource_get_client(popup->resource)); return; }
    p->server = s;
    p->popup = popup;
    watch(&popup->base->surface->events.commit, &p->commit, popup_commit);
    watch(&popup->events.reposition, &p->reposition, popup_reposition);
    watch(&popup->events.destroy, &p->destroy, popup_destroy);
}

/* A normal window (a helper such as an on-screen keyboard without layer-shell) covers the first display. */
static void toplevel_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, commit);
    if (!t->toplevel->base->initial_commit) return;
    struct wlr_output *out = output_under_cursor(t->server);
    struct wlr_box box = {0};
    if (out) wlr_output_layout_get_box(t->server->layout, out, &box);
    wlr_scene_node_set_position(&t->tree->node, box.x, box.y);
    wlr_xdg_toplevel_set_size(t->toplevel, box.width, box.height);
    wlr_xdg_toplevel_set_fullscreen(t->toplevel, true);
}

static void toplevel_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, map);
    if (!t->server->focus) focus_surface(t->server, t->toplevel->base->surface);
}

static void toplevel_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Toplevel *t = wl_container_of(listener, t, destroy);
    if (t->server->focus == t->toplevel->base->surface) t->server->focus = NULL;
    wl_list_remove(&t->commit.link);
    wl_list_remove(&t->map.link);
    wl_list_remove(&t->destroy.link);
    struct Server *s = t->server;
    free(t);
    refocus(s);
}

static void new_toplevel(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_toplevel);
    struct wlr_xdg_toplevel *toplevel = data;
    struct Toplevel *t = calloc(1, sizeof(*t));
    if (!t) { wl_client_post_no_memory(wl_resource_get_client(toplevel->resource)); return; }
    t->server = s;
    t->toplevel = toplevel;
    t->tree = wlr_scene_xdg_surface_create(s->layers[ZWLR_LAYER_SHELL_V1_LAYER_TOP], toplevel->base);
    toplevel->base->data = t->tree;
    watch(&toplevel->base->surface->events.commit, &t->commit, toplevel_commit);
    watch(&toplevel->base->surface->events.map, &t->map, toplevel_map);
    watch(&toplevel->events.destroy, &t->destroy, toplevel_destroy);
}

/* ---- outputs ---- */

/* A scale from the display's pixel density, so a 4K panel is not unreadably small. */
static float computed_scale(struct wlr_output *out, int width) {
    if (out->phys_width < 150 || width <= 0) return 1; /* unknown, a projector or a bogus EDID */
    double dpi = width * 25.4 / out->phys_width;
    /* Retina MacBooks (about 220 dpi) look best at 1.5, like the desktop's first scale (src/wayland/server.c). */
    return dpi >= 260 ? 2.0f : dpi >= 150 ? 1.5f : 1.0f;
}

static struct wlr_output_mode *find_mode(struct wlr_output *out, const struct Rule *r) {
    struct wlr_output_mode *m, *best = NULL;
    wl_list_for_each(m, &out->modes, link) {
        if (m->width != r->width || m->height != r->height) continue;
        if (r->refresh_mhz && abs(m->refresh - r->refresh_mhz) > 500) continue;
        if (!best || m->refresh > best->refresh) best = m;
    }
    return best;
}

/* Light a display with its rule's mode and scale; fall back to the preferred mode if that fails. */
static bool light(struct Output *o, const struct Rule *r) {
    struct wlr_output *out = o->output;
    struct wlr_output_mode *mode = r && r->width ? find_mode(out, r) : NULL;
    if (r && r->width && !mode) wlr_log(WLR_INFO, "%s has no mode %dx%d, using its preferred mode", out->name, r->width, r->height);
    for (int attempt = 0; attempt < 2; attempt++) {
        struct wlr_output_mode *use = mode ? mode : wlr_output_preferred_mode(out);
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, true);
        if (use) wlr_output_state_set_mode(&state, use);
        int width = use ? use->width : out->width;
        wlr_output_state_set_scale(&state, r && r->scale > 0 ? r->scale : computed_scale(out, width));
        bool ok = wlr_output_commit_state(out, &state);
        wlr_output_state_finish(&state);
        if (ok) { o->mode = use; return true; }
        if (!mode) break;
        wlr_log(WLR_ERROR, "Cannot light %s with the saved mode, trying its preferred mode", out->name);
        mode = NULL;
    }
    return false;
}

static void output_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Output *o = wl_container_of(listener, o, frame);
    wlr_scene_output_commit(o->scene, NULL);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(o->scene, &now);
}

/* The nested backends (a lab) resize their windows through this. */
static void output_request_state(struct wl_listener *listener, void *data) {
    struct Output *o = wl_container_of(listener, o, request_state);
    const struct wlr_output_event_request_state *e = data;
    wlr_output_commit_state(o->output, e->state);
    arrange(o->server);
}

static void output_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Output *o = wl_container_of(listener, o, destroy);
    wl_list_remove(&o->frame.link);
    wl_list_remove(&o->request_state.link);
    wl_list_remove(&o->destroy.link);
    wl_list_remove(&o->link);
    struct Server *s = o->server;
    free(o);
    arrange(s);
}

static void new_output(struct wl_listener *listener, void *data) {
    struct Server *s = wl_container_of(listener, s, new_output);
    struct wlr_output *out = data;
    if (!wlr_output_init_render(out, s->allocator, s->renderer)) return;
    struct Rule *r = rule_for(s, out->name);
    if (r && r->disabled) {
        wlr_log(WLR_INFO, "%s is turned off on the login screen", out->name);
        return;
    }
    struct Output *o = calloc(1, sizeof(*o));
    if (!o) return;
    o->server = s;
    o->output = out;
    if (!light(o, r)) {
        wlr_log(WLR_ERROR, "Cannot light %s", out->name);
        free(o);
        return;
    }
    o->scene = wlr_scene_output_create(s->scene, out);
    if (!o->scene) { free(o); return; }
    wl_list_insert(s->outputs.prev, &o->link);
    struct wlr_output_layout_output *lo = r && r->has_position ? wlr_output_layout_add(s->layout, out, r->x, r->y)
                                                               : wlr_output_layout_add_auto(s->layout, out);
    if (lo) wlr_scene_output_layout_add_output(s->scene_layout, lo, o->scene);
    watch(&out->events.frame, &o->frame, output_frame);
    watch(&out->events.request_state, &o->request_state, output_request_state);
    watch(&out->events.destroy, &o->destroy, output_destroy);
    wlr_log(WLR_INFO, "Login screen on %s: %dx%d at scale %.2f", out->name, out->width, out->height, out->scale);
    arrange(s);
}

/* ---- blanking after a while without input ---- */

static int blank(void *data) {
    struct Server *s = data;
    if (s->blanked) return 0;
    struct Output *o;
    wl_list_for_each(o, &s->outputs, link) {
        struct wlr_output_state off;
        wlr_output_state_init(&off);
        wlr_output_state_set_enabled(&off, false);
        wlr_output_commit_state(o->output, &off);
        wlr_output_state_finish(&off);
    }
    s->blanked = true;
    return 0;
}

static void unblank(struct Server *s) {
    s->blanked = false;
    struct Output *o;
    wl_list_for_each(o, &s->outputs, link) {
        struct wlr_output_state on;
        wlr_output_state_init(&on);
        wlr_output_state_set_enabled(&on, true);
        if (o->mode) wlr_output_state_set_mode(&on, o->mode);
        if (!wlr_output_commit_state(o->output, &on)) wlr_log(WLR_ERROR, "Cannot wake %s", o->output->name);
        wlr_output_state_finish(&on);
        wlr_output_schedule_frame(o->output);
    }
}

/* ---- the greeter process ---- */

static int quit_pipe[2] = {-1, -1};

/* Library threads (EGL drivers start some) may take a signal; a process-wide handler turns it into a byte on
 * a pipe so the event loop ends cleanly and hands the displays back turned off, never killed mid-frame. */
static void on_signal(int signal) {
    int saved = errno;
    unsigned char byte = (unsigned char)signal;
    if (write(quit_pipe[1], &byte, 1) < 0) {
    }
    errno = saved;
}

static int signal_from_pipe(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct Server *s = data;
    unsigned char byte;
    bool stop = false;
    while (read(fd, &byte, 1) > 0) {
        if (byte == SIGCHLD) {
            int status;
            pid_t pid;
            while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
                if (pid == s->child) {
                    s->status = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                    s->child = 0;
                    stop = true;
                }
            }
        } else {
            stop = true;
        }
    }
    if (stop) wl_display_terminate(s->display);
    return 0;
}

static bool xkb_name_ok(const char *name) {
    for (const char *c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == ',' || *c == '_' || *c == '-')) return false;
    return true;
}

static void handle_control_line(struct Server *s, const char *line) {
    char layouts[128] = "", variants[128] = "";
    if (sscanf(line, "layout %127s %127s", layouts, variants) < 1) return;
    if (!xkb_name_ok(layouts) || !xkb_name_ok(variants)) return;
    snprintf(s->layouts, sizeof s->layouts, "%s", layouts);
    snprintf(s->variants, sizeof s->variants, "%s", strcmp(variants, "-") == 0 ? "" : variants);
    wlr_log(WLR_INFO, "Keyboard layout %s (%s)", s->layouts, s->variants);
    apply_keymap(s);
}

static int control_readable(int fd, uint32_t mask, void *data) {
    struct Server *s = data;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        wl_event_source_remove(s->control_source);
        s->control_source = NULL;
        return 0;
    }
    ssize_t n = read(fd, s->control_buffer + s->control_length, sizeof s->control_buffer - 1 - s->control_length);
    if (n <= 0) return 0;
    s->control_length += (size_t)n;
    s->control_buffer[s->control_length] = 0;
    char *start = s->control_buffer, *newline;
    while ((newline = memchr(start, '\n', (size_t)(s->control_buffer + s->control_length - start)))) {
        *newline = 0;
        handle_control_line(s, start);
        start = newline + 1;
    }
    size_t used = (size_t)(start - s->control_buffer);
    memmove(s->control_buffer, start, s->control_length - used);
    s->control_length -= used;
    if (s->control_length >= sizeof s->control_buffer - 1) s->control_length = 0; /* an overlong line */
    return 0;
}

static pid_t spawn(struct Server *s, char **argv) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        dup2(pair[1], 3);
        setenv("STILLO_GREETER_CONTROL_FD", "3", 1);
        /* The greeter ends when the compositor does. */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        execvp(argv[0], argv);
        fprintf(stderr, "stillo-greeter-compositor: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(pair[1]);
    s->control = pair[0];
    fcntl(s->control, F_SETFL, O_NONBLOCK);
    s->control_source = wl_event_loop_add_fd(wl_display_get_event_loop(s->display), s->control, WL_EVENT_READABLE,
                                             control_readable, s);
    return pid;
}

static void usage(void) {
    fprintf(stderr, "Usage: stillo-greeter-compositor [--config FILE] [--displays FILE] -- PROGRAM [ARGS...]\n");
}

int main(int argc, char **argv) {
    struct Server s = {.blank_after = 300, .status = 1, .control = -1};
    const char *config = "/etc/stillo/greeter.conf", *displays = "/etc/stillo/greeter/displays.conf";
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) config = argv[++i];
        else if (strcmp(argv[i], "--displays") == 0 && i + 1 < argc) displays = argv[++i];
        else { usage(); return 2; }
    }
    if (i >= argc) { usage(); return 2; }
    char **program = argv + i;
    /* Nothing typed at the login screen ends up in a core dump. */
    prctl(PR_SET_DUMPABLE, 0);
    wlr_log_init(WLR_INFO, NULL);
    read_config(&s, config);
    read_displays(&s, displays);
    const char *layout = getenv("XKB_DEFAULT_LAYOUT"), *variant = getenv("XKB_DEFAULT_VARIANT");
    snprintf(s.layouts, sizeof s.layouts, "%s", layout ? layout : "");
    snprintf(s.variants, sizeof s.variants, "%s", variant ? variant : "");

    wl_list_init(&s.outputs);
    wl_list_init(&s.keyboards);
    wl_list_init(&s.surfaces);
    s.display = wl_display_create();
    if (!s.display) return 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(s.display);
    s.backend = wlr_backend_autocreate(loop, &s.session);
    if (!s.backend) return 1;
    s.renderer = wlr_renderer_autocreate(s.backend);
    /* No GPU renderer (a virtual machine without 3D): draw the login screen in software. */
    if (!s.renderer) {
        wlr_log(WLR_ERROR, "stillo-greeter: no GPU renderer could start, drawing in software instead");
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        s.renderer = wlr_pixman_renderer_create();
    }
    if (!s.renderer || !wlr_renderer_init_wl_display(s.renderer, s.display)) return 1;
    s.allocator = wlr_allocator_autocreate(s.backend, s.renderer);
    if (!s.allocator) return 1;
    wlr_compositor_create(s.display, 5, s.renderer);
    wlr_subcompositor_create(s.display);
    /* Copy and paste inside the greeter's own fields. No data-control: nothing can read it from outside. */
    wlr_data_device_manager_create(s.display);
    wlr_viewporter_create(s.display);
    s.scene = wlr_scene_create();
    s.layout = wlr_output_layout_create(s.display);
    s.scene_layout = wlr_scene_attach_output_layout(s.scene, s.layout);
    wlr_xdg_output_manager_v1_create(s.display, s.layout);
    for (int l = 0; l < 4; l++) s.layers[l] = wlr_scene_tree_create(&s.scene->tree);
    s.seat = wlr_seat_create(s.display, "seat0");
    s.cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(s.cursor, s.layout);
    s.xcursors = wlr_xcursor_manager_create(getenv("XCURSOR_THEME"), 24);
    wlr_xcursor_manager_load(s.xcursors, 1);
    struct wlr_xdg_shell *xdg = wlr_xdg_shell_create(s.display, 3);
    struct wlr_layer_shell_v1 *layer_shell = wlr_layer_shell_v1_create(s.display, 4);
    struct wlr_virtual_keyboard_manager_v1 *virtual_keyboards = wlr_virtual_keyboard_manager_v1_create(s.display);
    struct wlr_cursor_shape_manager_v1 *shapes = wlr_cursor_shape_manager_v1_create(s.display, 1);
    watch(&xdg->events.new_popup, &s.new_popup, new_popup);
    watch(&xdg->events.new_toplevel, &s.new_toplevel, new_toplevel);
    watch(&layer_shell->events.new_surface, &s.new_layer, new_layer);
    watch(&virtual_keyboards->events.new_virtual_keyboard, &s.new_virtual_keyboard, new_virtual_keyboard);
    watch(&shapes->events.request_set_shape, &s.set_shape, set_shape);
    watch(&s.backend->events.new_output, &s.new_output, new_output);
    watch(&s.backend->events.new_input, &s.new_input, new_input);
    watch(&s.cursor->events.motion, &s.motion, motion);
    watch(&s.cursor->events.motion_absolute, &s.absolute, absolute);
    watch(&s.cursor->events.button, &s.button, button);
    watch(&s.cursor->events.axis, &s.axis, axis);
    watch(&s.cursor->events.frame, &s.frame, frame);
    watch(&s.seat->events.request_set_cursor, &s.set_cursor, set_cursor);

    struct wl_event_source *signals = NULL;
    if (pipe2(quit_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        signals = wl_event_loop_add_fd(loop, quit_pipe[0], WL_EVENT_READABLE, signal_from_pipe, &s);
        struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART | SA_NOCLDSTOP};
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, NULL);
        sigaction(SIGINT, &action, NULL);
        sigaction(SIGHUP, &action, NULL);
        sigaction(SIGCHLD, &action, NULL);
    }
    const char *socket = wl_display_add_socket_auto(s.display);
    if (!socket || !wlr_backend_start(s.backend)) {
        wlr_log(WLR_ERROR, "Cannot start the display backend");
        return 1;
    }
    if (wl_list_empty(&s.outputs)) wlr_log(WLR_ERROR, "No display could be lit");
    setenv("WAYLAND_DISPLAY", socket, 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    unsetenv("DISPLAY");
    wlr_cursor_set_xcursor(s.cursor, s.xcursors, "default");
    if (s.blank_after > 0) {
        s.blank_timer = wl_event_loop_add_timer(loop, blank, &s);
        wl_event_source_timer_update(s.blank_timer, s.blank_after * 1000);
    }
    /* Tell the greeter which display holds the login card: displays.conf's primary, else the first. GTK
     * lists displays in the order they were lit, which is the order of s.outputs. */
    int index = 0, primary = 0;
    struct Output *o;
    wl_list_for_each(o, &s.outputs, link) {
        struct Rule *r = rule_for(&s, o->output->name);
        if (r && r->primary) primary = index;
        index++;
    }
    char primary_text[16];
    snprintf(primary_text, sizeof primary_text, "%d", primary);
    setenv("STILLO_GREETER_PRIMARY", primary_text, 1);
    s.child = spawn(&s, program);
    if (s.child <= 0) {
        wlr_log(WLR_ERROR, "Cannot start the greeter");
    } else {
        wl_display_run(s.display);
    }

    /* Stop the greeter if it is still there, then hand the displays back turned off. */
    if (s.child > 0) {
        kill(s.child, SIGTERM);
        for (int wait_ms = 0; wait_ms < 2000 && waitpid(s.child, NULL, WNOHANG) == 0; wait_ms += 50) usleep(50000);
        if (waitpid(s.child, NULL, WNOHANG) == 0) { kill(s.child, SIGKILL); waitpid(s.child, NULL, 0); }
    }
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    if (signals) wl_event_source_remove(signals);
    if (s.control_source) wl_event_source_remove(s.control_source);
    if (s.control >= 0) close(s.control);
    if (s.blank_timer) wl_event_source_remove(s.blank_timer);
    wl_display_destroy_clients(s.display);
    wl_list_remove(&s.new_popup.link);
    wl_list_remove(&s.new_toplevel.link);
    wl_list_remove(&s.new_layer.link);
    wl_list_remove(&s.new_virtual_keyboard.link);
    wl_list_remove(&s.set_shape.link);
    wl_list_remove(&s.motion.link);
    wl_list_remove(&s.absolute.link);
    wl_list_remove(&s.button.link);
    wl_list_remove(&s.axis.link);
    wl_list_remove(&s.frame.link);
    wl_list_remove(&s.set_cursor.link);
    wl_list_remove(&s.new_input.link);
    wl_list_remove(&s.new_output.link);
    if (s.session && s.session->active) {
        struct Output *o;
        wl_list_for_each(o, &s.outputs, link) {
            struct wlr_output_state off;
            wlr_output_state_init(&off);
            wlr_output_state_set_enabled(&off, false);
            if (!wlr_output_commit_state(o->output, &off)) wlr_log(WLR_ERROR, "Could not turn off %s", o->output->name);
            wlr_output_state_finish(&off);
        }
    }
    wlr_backend_destroy(s.backend);
    wlr_cursor_destroy(s.cursor);
    wlr_xcursor_manager_destroy(s.xcursors);
    wlr_output_layout_destroy(s.layout);
    wlr_scene_node_destroy(&s.scene->tree.node);
    wlr_allocator_destroy(s.allocator);
    wlr_renderer_destroy(s.renderer);
    wl_display_destroy(s.display);
    if (quit_pipe[0] >= 0) { close(quit_pipe[0]); close(quit_pipe[1]); }
    return s.status;
}
