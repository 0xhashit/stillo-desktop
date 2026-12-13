#include "internal.h"
#include <limits.h>
#include <math.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/util/log.h>

static struct wlr_output_configuration_v1 *snapshot(struct Desktop *d) {
    struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
    if (!config)
        return NULL;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) {
        struct wlr_output_configuration_head_v1 *head =
            wlr_output_configuration_head_v1_create(config, m->output);
        if (!head) {
            wlr_output_configuration_v1_destroy(config);
            return NULL;
        }
        struct wlr_output_layout_output *lo = wlr_output_layout_get(d->layout, m->output);
        head->state.enabled = m->output->enabled && lo;
        if (lo) {
            head->state.x = lo->x;
            head->state.y = lo->y;
        }
    }
    return config;
}

void fg_wl_publish_outputs(struct Desktop *d) {
    if (!d->output_manager || d->changing_outputs || d->dark)
        return;
    struct wlr_output_configuration_v1 *config = snapshot(d);
    if (config)
        wlr_output_manager_v1_set_configuration(d->output_manager, config);
}

static bool check_head(struct wlr_output_head_v1_state *s) {
    if (!s->enabled)
        return true;
    if (!isfinite(s->scale) || s->scale < 0.25f || s->scale > 8.0f || s->x < -65535 ||
        s->x > 65535 || s->y < -65535 || s->y > 65535)
        return false;
    return s->mode || (s->custom_mode.width > 0 && s->custom_mode.height > 0);
}

static bool program(struct Desktop *d, struct wlr_output_configuration_v1 *cfg, bool test) {
    bool any = false;
    struct wlr_output_configuration_head_v1 *h;
    wl_list_for_each(h, &cfg->heads, link) {
        if (!check_head(&h->state) || !h->state.output->data)
            return false;
        any |= h->state.enabled;
    }
    if (!any || wl_list_length(&cfg->heads) != wl_list_length(&d->monitors))
        return false;

    // Apply disabled heads first so their scanout resources can be reused.
    for (int enabled = 0; enabled <= 1; ++enabled) {
        wl_list_for_each(h, &cfg->heads, link) {
            struct wlr_output_head_v1_state *s = &h->state;
            if (s->enabled != enabled)
                continue;
            struct wlr_output_state state;
            wlr_output_state_init(&state);
            wlr_output_head_v1_state_apply(s, &state);
            bool ok = test ? wlr_output_test_state(s->output, &state)
                           : wlr_output_commit_state(s->output, &state);
            wlr_output_state_finish(&state);
            if (!ok)
                return false;
        }
    }
    if (test)
        return true;
    wl_list_for_each(h, &cfg->heads, link) {
        struct wlr_output_head_v1_state *s = &h->state;
        struct Monitor *m = s->output->data;
        if (!s->enabled) {
            wlr_output_layout_remove(d->layout, s->output);
            continue;
        }
        bool added = !wlr_output_layout_get(d->layout, s->output);
        struct wlr_output_layout_output *lo =
            wlr_output_layout_add(d->layout, s->output, s->x, s->y);
        if (!lo)
            return false;
        if (added)
            wlr_scene_output_layout_add_output(d->scene_layout, lo, m->scene);
        wlr_output_schedule_frame(s->output);
    }
    return true;
}

static void configure(struct Desktop *d, struct wlr_output_configuration_v1 *cfg, bool apply) {
    bool ok = !d->locked && program(d, cfg, true);
    if (ok && apply) {
        struct wlr_output_configuration_v1 *before = snapshot(d);
        d->changing_outputs = true;
        ok = before && program(d, cfg, false);
        if (!ok && before && !program(d, before, false))
            wlr_log(WLR_ERROR,
                    "Display rollback failed; hardware capabilities changed during commit");
        if (before)
            wlr_output_configuration_v1_destroy(before);
        d->changing_outputs = false;
        fg_wl_layout_changed(d);
    }
    if (ok)
        wlr_output_configuration_v1_send_succeeded(cfg);
    else
        wlr_output_configuration_v1_send_failed(cfg);
    wlr_output_configuration_v1_destroy(cfg);
    if (apply)
        fg_wl_publish_outputs(d);
}

static void on_test(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, output_test);
    configure(d, data, false);
}

static void on_apply(struct wl_listener *listener, void *data) {
    struct Desktop *d = wl_container_of(listener, d, output_apply);
    configure(d, data, true);
}

void fg_wl_output_management_init(struct Desktop *d) {
    d->output_manager = wlr_output_manager_v1_create(d->display);
    if (!d->output_manager)
        return;
    watch(&d->output_manager->events.test, &d->output_test, on_test);
    watch(&d->output_manager->events.apply, &d->output_apply, on_apply);
}
