/* Global shortcuts (stillo-global-shortcuts-v1): the key combinations the person allowed an app to use while
 * another app has the focus, such as Discord's push to talk. Only Stillo's GlobalShortcuts portal
 * (xdg-desktop-portal-stillo) sees this global; it asks the person first and keeps the list in
 * ~/.config/stillo/app-shortcuts.ini. Watching never takes the key away from the focused app, and nothing is
 * reported but the press and release of a registered combination. */
#define _DEFAULT_SOURCE /* readlink */
#include "internal.h"
#include "stillo-global-shortcuts-v1-protocol.h"
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef STILLO_LIBEXEC
#define STILLO_LIBEXEC "/usr/lib/stillo"
#endif

#define FG_COMBO_MODS (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)

struct Combo {
    struct wl_list link;
    struct wl_resource *resource;
    uint32_t id, keysym, mods;
};

/* A combination that went down: its release is reported when that key comes up. */
struct Held {
    struct wl_list link;
    struct wl_resource *resource;
    uint32_t id, keycode;
};

static struct {
    struct wl_global *global;
    struct wl_list combos, held;
    bool ready;
} keys;

bool fg_wl_global_keys_client(const struct wl_client *client) {
    pid_t pid = 0;
    wl_client_get_credentials((struct wl_client *)client, &pid, NULL, NULL);
    if (pid <= 0) return false;
    char link[64], exe[4096];
    snprintf(link, sizeof(link), "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(link, exe, sizeof(exe) - 1);
    if (n <= 0) return false;
    exe[n] = '\0';
    const char *lab = getenv("STILLO_SHORTCUTS_PORTAL_EXE"); /* a lab's own build of the portal */
    return strcmp(exe, STILLO_LIBEXEC "/xdg-desktop-portal-stillo") == 0 || (lab && *lab && strcmp(exe, lab) == 0);
}

bool fg_wl_global_keys_visible(const struct wl_client *client, const struct wl_global *global) {
    return !keys.global || global != keys.global || fg_wl_global_keys_client(client);
}

static void forget(struct wl_resource *resource, bool all, uint32_t id) {
    struct Combo *c, *ctmp;
    wl_list_for_each_safe(c, ctmp, &keys.combos, link) {
        if (c->resource != resource || (!all && c->id != id)) continue;
        wl_list_remove(&c->link);
        free(c);
    }
    struct Held *h, *htmp;
    wl_list_for_each_safe(h, htmp, &keys.held, link) {
        if (h->resource != resource || (!all && h->id != id)) continue;
        wl_list_remove(&h->link);
        free(h);
    }
}

static void add(struct wl_client *client, struct wl_resource *resource, uint32_t id, uint32_t keysym, uint32_t mods) {
    (void)client;
    forget(resource, false, id);
    struct Combo *c = calloc(1, sizeof(*c));
    if (!c) {
        wl_resource_post_no_memory(resource);
        return;
    }
    c->resource = resource;
    c->id = id;
    c->keysym = xkb_keysym_to_lower(keysym);
    c->mods = mods & FG_COMBO_MODS;
    wl_list_insert(&keys.combos, &c->link);
}

static void remove_combo(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    (void)client;
    forget(resource, false, id);
}

static void destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void resource_gone(struct wl_resource *resource) {
    forget(resource, true, 0);
}

static const struct stillo_global_shortcuts_v1_interface impl = {add, remove_combo, destroy};

static void bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &stillo_global_shortcuts_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!fg_wl_global_keys_client(client)) {
        wl_resource_post_error(r, WL_DISPLAY_ERROR_INVALID_OBJECT, "only Stillo's shortcuts portal may watch keys");
        return;
    }
    wl_resource_set_implementation(r, &impl, NULL, resource_gone);
}

/* Called for every key the compositor gets, before shortcuts and focus decide where it goes. A press counts
 * only while the screen is unlocked; a release always ends what its press started. */
void fg_wl_global_keys_key(struct Desktop *d, struct wlr_keyboard *kb, uint32_t keycode, bool pressed,
                           uint32_t time_msec) {
    if (!keys.ready) return;
    if (!pressed) {
        struct Held *h, *tmp;
        wl_list_for_each_safe(h, tmp, &keys.held, link) {
            if (h->keycode != keycode) continue;
            stillo_global_shortcuts_v1_send_released(h->resource, h->id, time_msec);
            wl_list_remove(&h->link);
            free(h);
        }
        return;
    }
    if (d->locked || wl_list_empty(&keys.combos)) return;
    /* The unshifted key, as desktop shortcuts match it, so that Ctrl+Shift+W is W with Ctrl and Shift. */
    xkb_layout_index_t layout = xkb_state_key_get_layout(kb->xkb_state, keycode + 8);
    const xkb_keysym_t *syms;
    if (xkb_keymap_key_get_syms_by_level(kb->keymap, keycode + 8, layout, 0, &syms) < 1) return;
    uint32_t sym = xkb_keysym_to_lower(syms[0]);
    uint32_t mods = wlr_keyboard_get_modifiers(kb) & FG_COMBO_MODS;
    struct Combo *c;
    wl_list_for_each(c, &keys.combos, link) {
        if (c->keysym != sym || c->mods != mods) continue;
        struct Held *h, *seen = NULL;
        wl_list_for_each(h, &keys.held, link)
            if (h->resource == c->resource && h->id == c->id) seen = h;
        if (seen) continue; /* already down on another keyboard */
        h = calloc(1, sizeof(*h));
        if (!h) continue;
        h->resource = c->resource;
        h->id = c->id;
        h->keycode = keycode;
        wl_list_insert(&keys.held, &h->link);
        stillo_global_shortcuts_v1_send_pressed(c->resource, c->id, time_msec);
    }
}

void fg_wl_global_keys_init(struct Desktop *d) {
    wl_list_init(&keys.combos);
    wl_list_init(&keys.held);
    keys.global = wl_global_create(d->display, &stillo_global_shortcuts_v1_interface, 1, NULL, bind);
    keys.ready = true;
}

void fg_wl_global_keys_finish(void) {
    if (!keys.ready) return;
    if (keys.global) wl_global_destroy(keys.global);
    keys.global = NULL;
    keys.ready = false;
}
