/* One input method per seat, with text-input v3 on the application side.
 * An ordinary Wayland client may edit its own focused text. Only the IME
 * selected at session start can receive text or hold a keyboard grab. */
#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include <glib.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-protocols/text-input-unstable-v3-enum.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>

struct TextInput {
    struct wlr_text_input_v3 *input;
    struct wl_listener enable, disable, commit, destroy;
};

struct Candidate {
    struct wlr_input_popup_surface_v2 *popup;
    struct wlr_scene_tree *tree;
    struct wlr_box last;
    bool sent;
    struct wl_listener commit, destroy;
};

struct VirtualKeyboard {
    struct wlr_virtual_keyboard_v1 *device;
    struct wl_listener key, modifiers, destroy;
};

static struct {
    struct Desktop *desktop;
    struct wlr_text_input_manager_v3 *inputs;
    struct wlr_input_method_manager_v2 *methods;
    struct wlr_virtual_keyboard_manager_v1 *virtuals;
    struct wlr_input_method_v2 *method;
    struct wlr_text_input_v3 *enabled;
    struct wl_listener focus, new_input, new_method, new_virtual;
    struct wl_listener commit, popup, grab, destroy;
    struct stat executable;
} relay;

/* Use the executable identity captured before accepting connections. Neither a
 * client-supplied app ID nor the name of the executable authorizes a grab. */
bool fg_wl_text_input_visible(const struct wl_client *client, const struct wl_global *global) {
    if ((!relay.methods || global != relay.methods->global) && (!relay.virtuals || global != relay.virtuals->global))
        return true;
    pid_t pid;
    uid_t uid;
    wl_client_get_credentials((struct wl_client *)client, &pid, &uid, NULL);
    if (uid != getuid() || pid <= 0) return false;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/exe", (int)pid);
    struct stat bin;
    return stat(path, &bin) == 0 && bin.st_dev == relay.executable.st_dev && bin.st_ino == relay.executable.st_ino;
}

static bool focused(struct wlr_text_input_v3 *t) {
    struct Desktop *d = relay.desktop;
    return t && !d->locked && t->seat == d->seat && t->focused_surface &&
           t->focused_surface == d->seat->keyboard_state.focused_surface;
}

static bool eligible(void) {
    struct wlr_text_input_v3 *t = relay.enabled;
    if (!focused(t) || !t->current_enabled) return false;
    /* Keep password and PIN fields on the physical keyboard path. */
    uint32_t hint = t->current.content_type.hint, purpose = t->current.content_type.purpose;
    return !(hint & (ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA)) &&
           purpose != ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD && purpose != ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN;
}

static bool active(void) {
    return relay.method && relay.method->client_active && eligible();
}

static void position_popup(struct Candidate *c) {
    struct Desktop *d = relay.desktop;
    struct wlr_surface *surface = c->popup->surface;
    bool show = active() && surface->mapped && !d->switcher;
    struct wlr_text_input_v3 *t = relay.enabled;
    int x = 0, y = 0;
    if (show) {
        struct wlr_surface *root = wlr_surface_get_root_surface(t->focused_surface);
        struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(root);
        struct wlr_layer_surface_v1 *layer = wlr_layer_surface_v1_try_from_wlr_surface(root);
        struct wlr_scene_tree *tree = xdg ? xdg->data : layer ? layer->data : NULL;
        show = tree && wlr_scene_node_coords(&tree->node, &x, &y);
        if (show && xdg) {
            x -= xdg->geometry.x;
            y -= xdg->geometry.y;
        }
    }
    wlr_scene_node_set_enabled(&c->tree->node, show);
    if (!show) {
        c->sent = false;
        return;
    }
    struct wlr_box cursor = {0};
    if (t->active_features & WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE)
        cursor = t->current.cursor_rectangle;
    x += CLAMP(cursor.x, 0, t->focused_surface->current.width);
    y += CLAMP(cursor.y, 0, t->focused_surface->current.height);
    cursor.height = CLAMP(cursor.height, 0, t->focused_surface->current.height);
    FgRect area = fg_wl_area(d, x, y, true);
    int px = CLAMP(x, area.x, area.x + MAX(0, area.width - surface->current.width));
    int py = y + cursor.height;
    if (py + surface->current.height > area.y + area.height) py = y - surface->current.height;
    py = MAX(py, area.y);
    wlr_scene_node_set_position(&c->tree->node, px, py);
    cursor.x = x - px;
    cursor.y = y - py;
    if (!c->sent || !wlr_box_equal(&cursor, &c->last)) {
        wlr_input_popup_surface_v2_send_text_input_rectangle(c->popup, &cursor);
        c->last = cursor;
        c->sent = true;
    }
}

void fg_wl_text_input_arrange(void) {
    if (!relay.method) return;
    struct wlr_input_popup_surface_v2 *popup;
    wl_list_for_each(popup, &relay.method->popup_surfaces, link)
        if (popup->data) position_popup(popup->data);
}

static void popup_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Candidate *c = wl_container_of(listener, c, commit);
    position_popup(c);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Candidate *c = wl_container_of(listener, c, destroy);
    c->popup->data = NULL;
    wl_list_remove(&c->commit.link);
    wl_list_remove(&c->destroy.link);
    wlr_scene_node_destroy(&c->tree->node);
    free(c);
}

static void popup_create(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_input_popup_surface_v2 *popup = data;
    struct Candidate *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->tree = wlr_scene_tree_create(relay.desktop->normal_tree);
    if (!c->tree || !wlr_scene_subsurface_tree_create(c->tree, popup->surface)) {
        if (c->tree) wlr_scene_node_destroy(&c->tree->node);
        free(c);
        return;
    }
    c->popup = popup;
    popup->data = c;
    watch(&popup->surface->events.commit, &c->commit, popup_commit);
    watch(&popup->events.destroy, &c->destroy, popup_destroy);
    position_popup(c);
}

static void deactivate(void) {
    if (!relay.method || !relay.method->active) return;
    wlr_input_method_v2_send_deactivate(relay.method);
    wlr_input_method_v2_send_done(relay.method);
    fg_wl_text_input_arrange();
}

static void sync_method(void) {
    struct wlr_input_method_v2 *m = relay.method;
    if (!m) return;
    if (!eligible()) {
        deactivate();
        return;
    }
    if (!m->active) wlr_input_method_v2_send_activate(m);
    struct wlr_text_input_v3_state *s = &relay.enabled->current;
    uint32_t features = relay.enabled->active_features;
    if (features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT)
        wlr_input_method_v2_send_surrounding_text(m, s->surrounding.text, s->surrounding.cursor, s->surrounding.anchor);
    if (features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE)
        wlr_input_method_v2_send_content_type(m, s->content_type.hint, s->content_type.purpose);
    wlr_input_method_v2_send_text_change_cause(m, s->text_change_cause);
    wlr_input_method_v2_send_done(m);
    if (m->keyboard_grab && !m->keyboard_grab->keyboard)
        wlr_input_method_keyboard_grab_v2_set_keyboard(m->keyboard_grab, wlr_seat_get_keyboard(m->seat));
    fg_wl_text_input_arrange();
}

static void disable(struct wlr_text_input_v3 *t) {
    if (relay.enabled != t) return;
    relay.enabled = NULL;
    deactivate();
}

static void text_disable(struct wl_listener *listener, void *data) {
    (void)data;
    struct TextInput *input = wl_container_of(listener, input, disable);
    disable(input->input);
}

static void text_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct TextInput *input = wl_container_of(listener, input, destroy);
    disable(input->input);
    wl_list_remove(&input->enable.link);
    wl_list_remove(&input->disable.link);
    wl_list_remove(&input->commit.link);
    wl_list_remove(&input->destroy.link);
    free(input);
}

static void text_update(struct wlr_text_input_v3 *t) {
    if (!focused(t) || !t->current_enabled || (relay.enabled && relay.enabled != t)) return;
    relay.enabled = t;
    sync_method();
}

static void text_enable(struct wl_listener *listener, void *data) {
    (void)data;
    struct TextInput *input = wl_container_of(listener, input, enable);
    text_update(input->input);
}

static void text_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct TextInput *input = wl_container_of(listener, input, commit);
    text_update(input->input);
}

static void enter(struct wlr_text_input_v3 *t) {
    struct Desktop *d = relay.desktop;
    struct wlr_surface *focus = d->seat->keyboard_state.focused_surface;
    if (t->seat == d->seat && !d->locked && focus &&
        wl_resource_get_client(t->resource) == wl_resource_get_client(focus->resource))
        wlr_text_input_v3_send_enter(t, focus);
}

static void focus_change(struct wl_listener *listener, void *data) {
    (void)listener;
    (void)data;
    if (relay.enabled) disable(relay.enabled);
    struct wlr_text_input_v3 *t;
    wl_list_for_each(t, &relay.inputs->text_inputs, link) {
        if (t->focused_surface) wlr_text_input_v3_send_leave(t);
        enter(t);
    }
}

static void new_input(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_text_input_v3 *t = data;
    struct TextInput *input = calloc(1, sizeof(*input));
    if (!input) {
        wl_resource_post_no_memory(t->resource);
        return;
    }
    input->input = t;
    watch(&t->events.enable, &input->enable, text_enable);
    watch(&t->events.commit, &input->commit, text_commit);
    watch(&t->events.disable, &input->disable, text_disable);
    watch(&t->events.destroy, &input->destroy, text_destroy);
    enter(t);
}

static void method_commit(struct wl_listener *listener, void *data) {
    (void)listener;
    (void)data;
    /* wlroots drops commits with an obsolete done serial. Check focus again
     * because the seat may have moved or locked since the IME got its event. */
    if (!active()) return;
    struct wlr_input_method_v2_state *s = &relay.method->current;
    struct wlr_text_input_v3 *t = relay.enabled;
    if (s->delete.before_length || s->delete.after_length)
        wlr_text_input_v3_send_delete_surrounding_text(t, s->delete.before_length, s->delete.after_length);
    if (s->commit_text) wlr_text_input_v3_send_commit_string(t, s->commit_text);
    if (s->preedit.text) wlr_text_input_v3_send_preedit_string(t, s->preedit.text, s->preedit.cursor_begin, s->preedit.cursor_end);
    wlr_text_input_v3_send_done(t);
}

static void method_destroy(struct wl_listener *listener, void *data) {
    (void)listener;
    (void)data;
    if (active()) {
        wlr_text_input_v3_send_preedit_string(relay.enabled, "", 0, 0);
        wlr_text_input_v3_send_done(relay.enabled);
    }
    relay.method = NULL;
    wl_list_remove(&relay.commit.link);
    wl_list_remove(&relay.popup.link);
    wl_list_remove(&relay.grab.link);
    wl_list_remove(&relay.destroy.link);
}

static void grab_keyboard(struct wl_listener *listener, void *data) {
    (void)listener;
    if (!active()) return;
    wlr_input_method_keyboard_grab_v2_set_keyboard(data, wlr_seat_get_keyboard(relay.desktop->seat));
}

static void new_method(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_input_method_v2 *m = data;
    if (m->seat != relay.desktop->seat || relay.method) {
        wlr_input_method_v2_send_unavailable(m);
        return;
    }
    relay.method = m;
    watch(&m->events.commit, &relay.commit, method_commit);
    watch(&m->events.destroy, &relay.destroy, method_destroy);
    watch(&m->events.grab_keyboard, &relay.grab, grab_keyboard);
    watch(&m->events.new_popup_surface, &relay.popup, popup_create);
    sync_method();
}

static struct wlr_input_method_keyboard_grab_v2 *input_grab(struct wlr_keyboard *kb) {
    if (!active() || relay.desktop->switcher || !relay.method->keyboard_grab) return NULL;
    struct wlr_input_method_keyboard_grab_v2 *grab = relay.method->keyboard_grab;
    if (grab->keyboard != kb) wlr_input_method_keyboard_grab_v2_set_keyboard(grab, kb);
    return grab;
}

bool fg_wl_text_input_key(struct wlr_keyboard *kb, struct wlr_keyboard_key_event *e) {
    struct wlr_input_method_keyboard_grab_v2 *grab = input_grab(kb);
    if (!grab) return false;
    wlr_input_method_keyboard_grab_v2_send_key(grab, e->time_msec, e->keycode, e->state);
    return true;
}

bool fg_wl_text_input_modifiers(struct wlr_keyboard *kb) {
    struct wlr_input_method_keyboard_grab_v2 *grab = input_grab(kb);
    if (!grab) return false;
    wlr_input_method_keyboard_grab_v2_send_modifiers(grab, &kb->modifiers);
    return true;
}

/* Return unconsumed keys straight to the client. Never turn IME-generated
 * events back into compositor shortcuts, VT switches or lock-screen input. */
static bool can_forward(struct VirtualKeyboard *v) {
    return active() && !relay.desktop->switcher && v->device->seat == relay.desktop->seat &&
           wl_resource_get_client(v->device->resource) == wl_resource_get_client(relay.method->resource);
}

static void virtual_key(struct wl_listener *listener, void *data) {
    struct VirtualKeyboard *v = wl_container_of(listener, v, key);
    struct wlr_keyboard_key_event *e = data;
    if (can_forward(v)) wlr_seat_keyboard_notify_key(v->device->seat, e->time_msec, e->keycode, e->state);
}

static void virtual_modifiers(struct wl_listener *listener, void *data) {
    (void)data;
    struct VirtualKeyboard *v = wl_container_of(listener, v, modifiers);
    if (can_forward(v)) wlr_seat_keyboard_notify_modifiers(v->device->seat, &v->device->keyboard.modifiers);
}

static void virtual_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct VirtualKeyboard *v = wl_container_of(listener, v, destroy);
    wl_list_remove(&v->key.link);
    wl_list_remove(&v->modifiers.link);
    wl_list_remove(&v->destroy.link);
    free(v);
}

static void new_virtual(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_virtual_keyboard_v1 *device = data;
    struct VirtualKeyboard *v = calloc(1, sizeof(*v));
    if (!v) {
        wl_resource_post_no_memory(device->resource);
        return;
    }
    v->device = device;
    watch(&device->keyboard.events.key, &v->key, virtual_key);
    watch(&device->keyboard.events.modifiers, &v->modifiers, virtual_modifiers);
    watch(&device->keyboard.base.events.destroy, &v->destroy, virtual_destroy);
}

void fg_wl_text_input_init(struct Desktop *d) {
    relay.desktop = d;
    relay.inputs = wlr_text_input_manager_v3_create(d->display);
    if (!relay.inputs) return;
    watch(&relay.inputs->events.new_text_input, &relay.new_input, new_input);
    watch(&d->seat->keyboard_state.events.focus_change, &relay.focus, focus_change);
    const char *path = getenv("STILLO_INPUT_METHOD_EXE");
    if (!path || path[0] != '/' || stat(path, &relay.executable) != 0 || !S_ISREG(relay.executable.st_mode)) return;
    relay.methods = wlr_input_method_manager_v2_create(d->display);
    if (!relay.methods) return;
    watch(&relay.methods->events.new_input_method, &relay.new_method, new_method);
    relay.virtuals = wlr_virtual_keyboard_manager_v1_create(d->display);
    if (relay.virtuals) watch(&relay.virtuals->events.new_virtual_keyboard, &relay.new_virtual, new_virtual);
}

void fg_wl_text_input_finish(void) {
    if (relay.inputs) {
        wl_list_remove(&relay.new_input.link);
        wl_list_remove(&relay.focus.link);
    }
    if (relay.methods) wl_list_remove(&relay.new_method.link);
    if (relay.virtuals) wl_list_remove(&relay.new_virtual.link);
}
