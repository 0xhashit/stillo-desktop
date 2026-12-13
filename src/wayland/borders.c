/* Profile borders: a subtle coloured line around the windows of an app profile that has a border colour
 * (src/core/profile-style.h). The window's profile is read once from its process's STILLO_APP_PROFILE;
 * the colour follows app-profiles.ini, which an inotify watch reloads.
 *
 * The line sits just outside a floating window, following its 10px corners, and just inside a window
 * that fills a zone or the screen, where outside would be off screen. Fullscreen windows have none.
 * The line never takes pointer input. */
#include "motion.h"
#include "../core/app-profile.h"
#include "../core/profile-style.h"
#include <glib.h>
#include <sys/inotify.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_xdg_shell.h>

enum { RADIUS = 10 };

struct Border {
    struct Window *window;
    struct wlr_surface *surface;
    struct wlr_scene_buffer *line; /* NULL while the profile has no colour */
    char tag[256];
    uint32_t color;
    int width, height, radius;
    bool inside;
    double scale;
    struct wl_listener commit;
    struct wl_list link;
};

static struct wl_list all = {&all, &all};
static struct wl_event_source *watch_source;
static int watch_fd = -1;

static struct Border *find(struct Window *w) {
    struct Border *b;
    wl_list_for_each(b, &all, link) if (b->window == w) return b;
    return NULL;
}

static bool no_input(struct wlr_scene_buffer *buffer, double *sx, double *sy) {
    (void)buffer; (void)sx; (void)sy;
    return false;
}

static double output_scale(struct Desktop *d) {
    double scale = 1;
    struct Monitor *m;
    wl_list_for_each(m, &d->monitors, link) if (m->output && m->output->scale > scale) scale = m->output->scale;
    return scale;
}

static bool fullscreen(struct Window *w) {
    return w->xdg ? w->xdg->current.fullscreen : w->x11->fullscreen;
}

static bool fills(struct Window *w) {
    if (w->zone != FG_ZONE_NONE) return true;
    return w->xdg ? w->xdg->current.maximized : (w->x11->maximized_horz && w->x11->maximized_vert);
}

static void drop_line(struct Border *b) {
    if (b->line) wlr_scene_node_destroy(&b->line->node);
    b->line = NULL;
    b->width = b->height = 0;
}

static void update(struct Border *b) {
    struct Window *w = b->window;
    uint32_t color;
    if (!w->mapped || fullscreen(w) || !fg_profile_border(b->tag, &color)) {
        drop_line(b);
        return;
    }
    FgRect box = fg_wl_geometry(w);
    if (box.width < 8 || box.height < 8) {
        drop_line(b);
        return;
    }
    bool inside = fills(w);
    int radius = inside ? 0 : RADIUS, line = FG_PROFILE_BORDER_WIDTH;
    double scale = output_scale(w->desktop);
    if (!b->line) {
        b->line = wlr_scene_buffer_create(w->tree, NULL);
        if (!b->line) return;
        b->line->point_accepts_input = no_input;
    }
    if (b->width != box.width || b->height != box.height || b->color != color || b->inside != inside ||
        b->radius != radius || b->scale != scale) {
        double rgba[4] = {((color >> 16) & 255) / 255., ((color >> 8) & 255) / 255., (color & 255) / 255., 0.9};
        fg_wl_border_paint(b->line, box.width, box.height, scale, radius, line, rgba, inside);
        b->width = box.width;
        b->height = box.height;
        b->color = color;
        b->inside = inside;
        b->radius = radius;
        b->scale = scale;
    }
    wlr_scene_node_set_position(&b->line->node, inside ? 0 : -line, inside ? 0 : -line);
    wlr_scene_node_raise_to_top(&b->line->node);
}

static void committed(struct wl_listener *listener, void *data) {
    (void)data;
    struct Border *b = wl_container_of(listener, b, commit);
    update(b);
}

static int config_changed(int fd, uint32_t mask, void *data) {
    (void)mask; (void)data;
    char events[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool ours = false;
    ssize_t n;
    while ((n = read(fd, events, sizeof events)) > 0) {
        for (char *p = events; p < events + n;) {
            struct inotify_event *e = (struct inotify_event *)p;
            if (e->len && strcmp(e->name, fg_profile_styles_file()) == 0) ours = true;
            p += sizeof(*e) + e->len;
        }
    }
    if (ours) fg_wl_borders_refresh_all();
    return 0;
}

static void watch_config(struct Desktop *d) {
    if (watch_fd >= 0) return;
    g_autofree char *dir = fg_profile_styles_dir();
    g_mkdir_with_parents(dir, 0700);
    watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch_fd < 0) return;
    if (inotify_add_watch(watch_fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE) < 0) {
        close(watch_fd);
        watch_fd = -1;
        return;
    }
    watch_source = wl_event_loop_add_fd(wl_display_get_event_loop(d->display), watch_fd, WL_EVENT_READABLE,
                                        config_changed, NULL);
}

void fg_wl_borders_attach(struct Window *w) {
    struct wlr_surface *s = fg_wl_surface(w);
    if (!s || find(w) || (w->x11 && w->x11->override_redirect)) return;
    pid_t pid = 0;
    if (w->xdg) wl_client_get_credentials(wl_resource_get_client(w->xdg->base->resource), &pid, NULL, NULL);
    else pid = w->x11->pid;
    char tag[256];
    if (!fg_app_profile_of_pid(pid, tag, sizeof tag)) return; /* not started in a profile */
    struct Border *b = calloc(1, sizeof(*b));
    if (!b) return;
    b->window = w;
    b->surface = s;
    snprintf(b->tag, sizeof b->tag, "%s", tag);
    watch_config(w->desktop);
    watch(&s->events.commit, &b->commit, committed);
    wl_list_insert(&all, &b->link);
    update(b);
}

void fg_wl_borders_detach(struct Window *w) {
    struct Border *b = find(w);
    if (!b) return;
    drop_line(b);
    wl_list_remove(&b->commit.link);
    wl_list_remove(&b->link);
    free(b);
}

/* A window changed placement without a new buffer: maximized, snapped or restored. */
void fg_wl_borders_refresh(struct Window *w) {
    struct Border *b = find(w);
    if (b) update(b);
}

void fg_wl_borders_refresh_all(void) {
    fg_profile_styles_reload();
    struct Border *b;
    wl_list_for_each(b, &all, link) update(b);
}

void fg_wl_borders_finish(void) {
    if (watch_source) wl_event_source_remove(watch_source);
    watch_source = NULL;
    if (watch_fd >= 0) close(watch_fd);
    watch_fd = -1;
}
