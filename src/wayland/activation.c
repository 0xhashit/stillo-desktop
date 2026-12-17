/* xdg-activation: an app asks to bring one of its windows forward.
 *
 * Stillo serves the protocol itself instead of through wlroots, because wlroots drops every request whose token
 * it did not accept, and the most common hand-off between apps arrives that way. "Open in File Manager" or a
 * link in an app that cannot make a token (an X11 Electron app such as Codex, or one that passes an empty
 * token to the portal) reaches a file manager or browser that is already running. It presents its existing
 * window with a token it made itself, without the keyboard, and so wlroots threw it away: the window stayed
 * behind or minimized while the user waited for it.
 *
 * A window comes forward when the user started it:
 *   - the token came from a shell action (dock, launcher, Settings gear), or from the window that had the keyboard
 *     when it was made (a link opened from the focused app);
 *   - the user clicked a notification banner or shell panel a moment ago (the app answers the banner's action);
 *   - hand-off: the user clicked or pressed Enter in a window a moment ago, and the app asking claims no window
 *     of its own as the reason (its token names no surface, or it has none). That is another app it just woke.
 * Apps also use activation only to ask for attention: Qt's QWindow::alert(), which Telegram calls for every
 * new message, makes a token naming its own window. Such a request never brings the window forward.
 */
#include "internal.h"
#include "xdg-activation-v1-protocol.h"
#include <wlr/util/log.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>

/* Clicking a notification banner or a shell panel lets the app it names come forward this long after. */
#define ACTIVATE_AFTER_PANEL_USEC (2 * G_USEC_PER_SEC)
/* A click or Enter in a window lets another app it hands work to come forward this long after: long enough for
 * xdg-open to start a browser process that passes the link to the running one. */
#define ACTIVATE_AFTER_PRESS_USEC (3 * G_USEC_PER_SEC)
/* Tokens nobody used are forgotten after this long, as in wlroots. */
#define TOKEN_LIFETIME_USEC (30 * G_USEC_PER_SEC)

typedef struct {
    struct wl_list link;
    char name[33];
    int64_t made;
    bool trusted;      /* made by the shell or by the window that had the keyboard */
    bool own_surface;  /* the app named one of its own surfaces as the reason */
} Token;

typedef struct {
    struct Desktop *desktop;
    struct wl_resource *resource;
    struct wlr_seat *seat;
    uint32_t serial;
    struct wlr_surface *surface;
    struct wl_listener surface_destroy;
    bool committed;
} TokenRequest;

static struct wl_list tokens;  /* Token.link */
static struct wl_global *global;

static bool recent(int64_t when, int64_t span) {
    return when && g_get_monotonic_time() - when < span;
}

static void forget(Token *t) {
    wl_list_remove(&t->link);
    g_free(t);
}

static void forget_expired(void) {
    Token *t, *tmp;
    int64_t now = g_get_monotonic_time();
    wl_list_for_each_safe(t, tmp, &tokens, link)
        if (now - t->made > TOKEN_LIFETIME_USEC) forget(t);
}

static void request_surface_gone(struct wl_listener *listener, void *data) {
    (void)data;
    TokenRequest *r = wl_container_of(listener, r, surface_destroy);
    r->surface = NULL;
    wl_list_remove(&r->surface_destroy.link);
    wl_list_init(&r->surface_destroy.link);
}

static TokenRequest *request_from(struct wl_resource *resource) {
    return wl_resource_get_user_data(resource);
}

static void token_set_serial(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                             struct wl_resource *seat_resource) {
    (void)client;
    TokenRequest *r = request_from(resource);
    if (!r) return;
    if (r->committed) {
        wl_resource_post_error(resource, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED, "token already committed");
        return;
    }
    struct wlr_seat_client *seat_client = wlr_seat_client_from_resource(seat_resource);
    r->seat = seat_client ? seat_client->seat : NULL;
    r->serial = serial;
}

static void token_set_app_id(struct wl_client *client, struct wl_resource *resource, const char *app_id) {
    (void)client;
    (void)app_id;
    TokenRequest *r = request_from(resource);
    if (r && r->committed)
        wl_resource_post_error(resource, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED, "token already committed");
}

static void token_set_surface(struct wl_client *client, struct wl_resource *resource,
                              struct wl_resource *surface_resource) {
    (void)client;
    TokenRequest *r = request_from(resource);
    if (!r) return;
    if (r->committed) {
        wl_resource_post_error(resource, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED, "token already committed");
        return;
    }
    if (r->surface) {
        wl_list_remove(&r->surface_destroy.link);
        wl_list_init(&r->surface_destroy.link);
    }
    r->surface = wlr_surface_from_resource(surface_resource);
    watch(&r->surface->events.destroy, &r->surface_destroy, request_surface_gone);
}

/* The token is trusted when the shell made it, or the window that has the keyboard made it in answer to the
 * user's own input (its serial is one the seat gave that app). */
static bool request_trusted(TokenRequest *r, struct wl_client *client) {
    struct Desktop *d = r->desktop;
    if (d->locked) return false;
    if (recent(d->layer_press_usec, ACTIVATE_AFTER_PANEL_USEC)) return true;
    if (!r->surface) return false;
    /* A layer role alone does not establish that the user acted on it. */
    if (!r->seat) return false;
    struct wlr_seat_client *seat_client = wlr_seat_client_for_wl_client(r->seat, client);
    if (!seat_client || !wlr_seat_client_validate_event_serial(seat_client, r->serial)) return false;
    struct wlr_surface *focus = r->seat->keyboard_state.focused_surface;
    return focus && wlr_surface_get_root_surface(focus) == wlr_surface_get_root_surface(r->surface);
}

static void token_commit(struct wl_client *client, struct wl_resource *resource) {
    TokenRequest *r = request_from(resource);
    if (!r) return;
    if (r->committed) {
        wl_resource_post_error(resource, XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED, "token already committed");
        return;
    }
    r->committed = true;
    forget_expired();
    Token *t = g_new0(Token, 1);
    for (int i = 0; i < 4; i++) snprintf(t->name + 8 * i, 9, "%08x", g_random_int());
    t->made = g_get_monotonic_time();
    t->trusted = request_trusted(r, client);
    t->own_surface = r->surface != NULL;
    wl_list_insert(&tokens, &t->link);
    xdg_activation_token_v1_send_done(resource, t->name);
}

static void token_destroy_request(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct xdg_activation_token_v1_interface token_impl = {
    .set_serial = token_set_serial,
    .set_app_id = token_set_app_id,
    .set_surface = token_set_surface,
    .commit = token_commit,
    .destroy = token_destroy_request,
};

static void token_resource_gone(struct wl_resource *resource) {
    TokenRequest *r = request_from(resource);
    if (!r) return;
    wl_list_remove(&r->surface_destroy.link);
    g_free(r);
}

static void activation_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void activation_get_token(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    struct wl_resource *token = wl_resource_create(client, &xdg_activation_token_v1_interface,
                                                   wl_resource_get_version(resource), id);
    if (!token) {
        wl_client_post_no_memory(client);
        return;
    }
    TokenRequest *r = g_new0(TokenRequest, 1);
    r->desktop = wl_resource_get_user_data(resource);
    r->resource = token;
    wl_list_init(&r->surface_destroy.link);
    wl_resource_set_implementation(token, &token_impl, r, token_resource_gone);
}

static Token *take(const char *name) {
    forget_expired();
    Token *t;
    wl_list_for_each(t, &tokens, link) {
        if (strcmp(t->name, name) == 0) {
            wl_list_remove(&t->link);
            return t;
        }
    }
    return NULL;
}

bool fg_wl_activation_allowed(struct Desktop *d, bool known, bool trusted, bool own_surface) {
    if (d->locked) return false;
    if (known && trusted) return true;
    if (recent(d->layer_press_usec, ACTIVATE_AFTER_PANEL_USEC)) return true;
    return !own_surface && recent(d->window_press_usec, ACTIVATE_AFTER_PRESS_USEC);
}

static void activation_activate(struct wl_client *client, struct wl_resource *resource, const char *name,
                                struct wl_resource *surface_resource) {
    (void)client;
    struct Desktop *d = wl_resource_get_user_data(resource);
    struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
    Token *t = take(name);
    bool allowed = fg_wl_activation_allowed(d, t != NULL, t && t->trusted, t && t->own_surface);
    if (t) g_free(t);
    struct Window *w = fg_wl_window_for_surface(d, surface);
    if (!w || w == d->focused) return;
    if (!allowed) {
        wlr_log(WLR_DEBUG, "Not raising a window that asked to come forward on its own");
        return;
    }
    fg_wl_focus(d, w);
}

static const struct xdg_activation_v1_interface activation_impl = {
    .destroy = activation_destroy,
    .get_activation_token = activation_get_token,
    .activate = activation_activate,
};

static void activation_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *resource = wl_resource_create(client, &xdg_activation_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &activation_impl, data, NULL);
}

void fg_wl_activation_init(struct Desktop *d) {
    wl_list_init(&tokens);
    global = wl_global_create(d->display, &xdg_activation_v1_interface, 1, d, activation_bind);
}

void fg_wl_activation_clear(struct Desktop *d) {
    d->layer_press_usec = d->window_press_usec = 0;
    Token *t, *tmp;
    wl_list_for_each_safe(t, tmp, &tokens, link) forget(t);
}

void fg_wl_activation_finish(struct Desktop *d) {
    fg_wl_activation_clear(d);
    if (global) wl_global_destroy(global);
    global = NULL;
}
