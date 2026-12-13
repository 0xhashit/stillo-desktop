/* The Wayland backend: one ext-session-lock-v1 surface per output, drawn into shared-memory buffers.
 * The compositor keeps the session hidden from the moment it accepts the lock until we unlock; if this
 * process dies first, the session stays locked and the supervisor starts a new locker. */
#include "lock.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include <errno.h>
#include <math.h>
#include <glib-unix.h>
#include <linux/input-event-codes.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

typedef struct Output Output;

typedef struct {
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int width, height;
    bool busy;
} Buffer;

struct Output {
    struct wl_output *output;
    uint32_t global;
    int scale;
    int mode_w, mode_h, transform; /* the current mode in pixels, to find a fractional scale */
    struct wl_surface *surface;
    struct wp_viewport *viewport;
    struct ext_session_lock_surface_v1 *lock_surface;
    Buffer buffers[2];
    bool configured, dirty, frame_pending;
    struct wl_callback *frame;
    FgView view;
    struct wl_list link;
};

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wl_pointer *pointer;
static struct ext_session_lock_manager_v1 *manager;
static struct wp_viewporter *viewporter;
static struct ext_session_lock_v1 *lock;
static struct wl_list outputs;
static bool locked, finished, quit;
static int status = FG_LOCK_CANNOT;
static GMainLoop *loop;

static struct xkb_context *xkb;
static struct xkb_keymap *keymap;
static struct xkb_state *xkb_state;
static int32_t repeat_rate = 25, repeat_delay = 600;
static guint repeat_timer;
static uint32_t repeat_key;

static Output *pointer_output;
static double pointer_x, pointer_y, moved_from_x, moved_from_y;
static struct wl_cursor_theme *cursor_theme;
static struct wl_surface *cursor_surface;

static void draw(Output *o);

/* ---- buffers ---- */

static void buffer_release(void *data, struct wl_buffer *wl_buffer) {
    (void)wl_buffer;
    ((Buffer *)data)->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void buffer_free(Buffer *b) {
    if (b->buffer) wl_buffer_destroy(b->buffer);
    if (b->data) munmap(b->data, b->size);
    memset(b, 0, sizeof(*b));
}

static Buffer *buffer_get(Output *o, int width, int height) {
    Buffer *b = NULL;
    for (int i = 0; i < 2; i++) {
        if (!o->buffers[i].busy) {
            b = &o->buffers[i];
            break;
        }
    }
    if (!b) return NULL;
    if (b->buffer && b->width == width && b->height == height) return b;
    buffer_free(b);
    int stride = width * 4;
    size_t size = (size_t)stride * (size_t)height;
    int fd = memfd_create("stillo-lock", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return NULL;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    b->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    b->data = data;
    b->size = size;
    b->width = width;
    b->height = height;
    return b;
}

/* ---- drawing ---- */

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
    (void)time;
    Output *o = data;
    wl_callback_destroy(callback);
    o->frame = NULL;
    o->frame_pending = false;
    if (o->dirty) draw(o);
}

static const struct wl_callback_listener frame_listener = {frame_done};

static void draw(Output *o) {
    if (!o->configured || !o->view.width || !o->view.height) return;
    if (o->frame_pending) {
        o->dirty = true;
        return;
    }
    /* With a fractional scale the compositor reports the next whole number and would scale our picture
     * down, blurring it. Instead draw at the output's real pixel size and let a viewport map it. */
    int scale = MAX(o->scale, 1);
    int mode_w = o->transform % 2 ? o->mode_h : o->mode_w, mode_h = o->transform % 2 ? o->mode_w : o->mode_h;
    bool fractional = o->viewport && mode_w > o->view.width && mode_h > 0 && mode_w != o->view.width * scale;
    int width, height;
    if (fractional) {
        width = mode_w;
        height = mode_h;
        o->view.scale = (double)mode_w / o->view.width;
    } else {
        width = o->view.width * scale;
        height = o->view.height * scale;
        o->view.scale = scale;
    }
    Buffer *b = buffer_get(o, width, height);
    if (!b) {
        o->dirty = true;
        return;
    }
    cairo_surface_t *surface =
        cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_RGB24, width, height, width * 4);
    cairo_t *cr = cairo_create(surface);
    fg_ui_draw(&o->view, cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    cairo_surface_destroy(surface);
    wl_surface_set_buffer_scale(o->surface, fractional ? 1 : scale);
    if (o->viewport) {
        if (fractional) wp_viewport_set_destination(o->viewport, o->view.width, o->view.height);
        else wp_viewport_set_destination(o->viewport, -1, -1);
    }
    wl_surface_attach(o->surface, b->buffer, 0, 0);
    wl_surface_damage_buffer(o->surface, 0, 0, width, height);
    o->frame = wl_surface_frame(o->surface);
    wl_callback_add_listener(o->frame, &frame_listener, o);
    o->frame_pending = true;
    o->dirty = false;
    b->busy = true;
    wl_surface_commit(o->surface);
}

static void choose_primary(void) {
    FgView *views[32];
    int count = 0;
    Output *o;
    wl_list_for_each(o, &outputs, link) if (count < 32) views[count++] = &o->view;
    fg_ui_choose_primary(views, count);
}

static void redraw_all(void) {
    Output *o;
    wl_list_for_each(o, &outputs, link) draw(o);
}

/* ---- lock surfaces ---- */

static void lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *surface, uint32_t serial,
                                   uint32_t width, uint32_t height) {
    Output *o = data;
    o->view.width = (int)width;
    o->view.height = (int)height;
    o->configured = true;
    ext_session_lock_surface_v1_ack_configure(surface, serial);
    o->frame_pending = false; /* a configure always gets a new buffer */
    /* Sizes are known only now, and the largest display leads when none is preferred. */
    Output *before = NULL, *other;
    wl_list_for_each(other, &outputs, link) if (other->view.primary) before = other;
    choose_primary();
    Output *after = NULL;
    wl_list_for_each(other, &outputs, link) if (other->view.primary) after = other;
    if (before != after) redraw_all();
    else draw(o);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {lock_surface_configure};

static void create_lock_surface(Output *o) {
    if (!lock || o->lock_surface || !o->output) return;
    o->surface = wl_compositor_create_surface(compositor);
    if (viewporter) o->viewport = wp_viewporter_get_viewport(viewporter, o->surface);
    o->lock_surface = ext_session_lock_v1_get_lock_surface(lock, o->surface, o->output);
    ext_session_lock_surface_v1_add_listener(o->lock_surface, &lock_surface_listener, o);
}

static void output_destroy(Output *o) {
    if (pointer_output == o) pointer_output = NULL;
    if (o->frame) wl_callback_destroy(o->frame);
    if (o->lock_surface) ext_session_lock_surface_v1_destroy(o->lock_surface);
    if (o->viewport) wp_viewport_destroy(o->viewport);
    if (o->surface) wl_surface_destroy(o->surface);
    for (int i = 0; i < 2; i++) buffer_free(&o->buffers[i]);
    if (o->output) wl_output_release(o->output);
    fg_ui_view_clear(&o->view);
    wl_list_remove(&o->link);
    g_free(o);
}

/* ---- outputs ---- */

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)output; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
    ((Output *)data)->transform = transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t w, int32_t h, int32_t r) {
    (void)output; (void)r;
    Output *o = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->mode_w = w;
        o->mode_h = h;
    }
}

static void output_done(void *data, struct wl_output *output) {
    (void)output;
    Output *o = data;
    choose_primary();
    if (o->configured) draw(o);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor) {
    (void)output;
    ((Output *)data)->scale = factor;
}

static void output_name(void *data, struct wl_output *output, const char *name) {
    (void)output;
    Output *o = data;
    g_free(o->view.name);
    o->view.name = g_strdup(name);
}

static void output_description(void *data, struct wl_output *output, const char *description) {
    (void)data; (void)output; (void)description;
}

static const struct wl_output_listener output_listener = {output_geometry, output_mode, output_done, output_scale,
                                                          output_name, output_description};

/* ---- keyboard ---- */

/* Name the active layout when there is more than one to switch between. */
static void report_layout(xkb_layout_index_t group) {
    fg_ui_set_layout(keymap, group);
}

static void keymap_event(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size) {
    (void)data; (void)kb;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *next = xkb_keymap_new_from_string(xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                         XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!next) return;
    if (xkb_state) xkb_state_unref(xkb_state);
    if (keymap) xkb_keymap_unref(keymap);
    keymap = next;
    xkb_state = xkb_state_new(keymap);
    report_layout(0);
}

static void enter_event(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface,
                        struct wl_array *keys) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void stop_repeat(void) {
    if (repeat_timer) g_source_remove(repeat_timer);
    repeat_timer = 0;
}

static void leave_event(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
    stop_repeat();
}

static void press(uint32_t key) {
    if (!xkb_state) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, key + 8);
    uint32_t codepoint = xkb_state_key_get_utf32(xkb_state, key + 8);
    bool ctrl = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    fg_ui_key(sym, codepoint, ctrl);
}

static gboolean repeat_again(gpointer data) {
    (void)data;
    press(repeat_key);
    return G_SOURCE_CONTINUE;
}

static gboolean repeat_start(gpointer data) {
    (void)data;
    press(repeat_key);
    repeat_timer = repeat_rate > 0 ? g_timeout_add(MAX(1000 / repeat_rate, 1), repeat_again, NULL) : 0;
    return G_SOURCE_REMOVE;
}

static void key_event(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key,
                      uint32_t state) {
    (void)data; (void)kb; (void)serial; (void)time;
    stop_repeat();
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    press(key);
    if (keymap && xkb_keymap_key_repeats(keymap, key + 8) && repeat_rate > 0) {
        repeat_key = key;
        repeat_timer = g_timeout_add((guint)MAX(repeat_delay, 1), repeat_start, NULL);
    }
}

static void modifiers_event(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t depressed,
                            uint32_t latched, uint32_t locked_mods, uint32_t group) {
    (void)data; (void)kb; (void)serial;
    if (!xkb_state) return;
    xkb_state_update_mask(xkb_state, depressed, latched, locked_mods, 0, 0, group);
    report_layout(group);
    fg_ui_set_caps_lock(xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0);
}

static void repeat_event(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb;
    repeat_rate = rate;
    repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {keymap_event, enter_event, leave_event, key_event,
                                                              modifiers_event, repeat_event};

/* ---- pointer ---- */

/* The password field follows the pointer to the display it moves to. */
static void activate(Output *target) {
    if (!target) return;
    FgView *views[32];
    int count = 0;
    Output *o;
    wl_list_for_each(o, &outputs, link) if (count < 32) views[count++] = &o->view;
    if (fg_ui_activate(&target->view, views, count)) redraw_all();
}

static Output *output_of(struct wl_surface *surface) {
    Output *o;
    wl_list_for_each(o, &outputs, link) if (o->surface == surface) return o;
    return NULL;
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t x, wl_fixed_t y) {
    (void)data;
    pointer_output = output_of(surface);
    pointer_x = wl_fixed_to_double(x);
    pointer_y = wl_fixed_to_double(y);
    /* Where the pointer happens to rest when the screen locks says nothing; only moving it does. */
    moved_from_x = pointer_x;
    moved_from_y = pointer_y;
    if (!cursor_theme) {
        int scale = pointer_output ? MAX(pointer_output->scale, 1) : 1;
        cursor_theme = wl_cursor_theme_load(NULL, 24 * scale, shm);
        if (cursor_theme) cursor_surface = wl_compositor_create_surface(compositor);
    }
    struct wl_cursor *cursor = cursor_theme ? wl_cursor_theme_get_cursor(cursor_theme, "left_ptr") : NULL;
    if (!cursor) cursor = cursor_theme ? wl_cursor_theme_get_cursor(cursor_theme, "default") : NULL;
    if (cursor && cursor->image_count) {
        struct wl_cursor_image *image = cursor->images[0];
        int scale = pointer_output ? MAX(pointer_output->scale, 1) : 1;
        wl_surface_set_buffer_scale(cursor_surface, scale);
        wl_surface_attach(cursor_surface, wl_cursor_image_get_buffer(image), 0, 0);
        wl_surface_damage_buffer(cursor_surface, 0, 0, (int32_t)image->width, (int32_t)image->height);
        wl_surface_commit(cursor_surface);
        wl_pointer_set_cursor(p, serial, cursor_surface, (int32_t)image->hotspot_x / scale,
                              (int32_t)image->hotspot_y / scale);
    }
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface) {
    (void)data; (void)p; (void)serial; (void)surface;
    pointer_output = NULL;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    (void)data; (void)p; (void)time;
    pointer_x = wl_fixed_to_double(x);
    pointer_y = wl_fixed_to_double(y);
    if (hypot(pointer_x - moved_from_x, pointer_y - moved_from_y) >= 24) activate(pointer_output);
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state) {
    (void)data; (void)p; (void)serial; (void)time;
    if (button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_RELEASED && pointer_output)
        fg_ui_click(&pointer_output->view, pointer_x, pointer_y);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}

/* wl_seat is bound at version 4, so the later pointer events (frame, axis source and so on) never come. */
static const struct wl_pointer_listener pointer_listener = {.enter = pointer_enter, .leave = pointer_leave,
                                                            .motion = pointer_motion, .button = pointer_button,
                                                            .axis = pointer_axis};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps) {
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
        keyboard = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) {
        wl_keyboard_release(keyboard);
        keyboard = NULL;
        stop_repeat();
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) {
        wl_pointer_release(pointer);
        pointer = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *s, const char *name) {
    (void)data; (void)s; (void)name;
}

static const struct wl_seat_listener seat_listener = {seat_capabilities, seat_name};

/* ---- registry ---- */

static void global_add(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version) {
    (void)data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, MIN(version, 4));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !seat) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, MIN(version, 4));
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    } else if (strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
        manager = wl_registry_bind(r, name, &ext_session_lock_manager_v1_interface, 1);
    } else if (strcmp(interface, wl_output_interface.name) == 0 && version >= 3) {
        Output *o = g_new0(Output, 1);
        o->global = name;
        o->scale = 1;
        o->output = wl_registry_bind(r, name, &wl_output_interface, MIN(version, 4));
        wl_output_add_listener(o->output, &output_listener, o);
        wl_list_insert(outputs.prev, &o->link);
        create_lock_surface(o);
    }
}

static void global_remove(void *data, struct wl_registry *r, uint32_t name) {
    (void)data; (void)r;
    Output *o, *next;
    wl_list_for_each_safe(o, next, &outputs, link) {
        if (o->global == name) {
            output_destroy(o);
            choose_primary();
            redraw_all();
        }
    }
}

static const struct wl_registry_listener registry_listener = {global_add, global_remove};

/* ---- the lock ---- */

static void lock_locked(void *data, struct ext_session_lock_v1 *l) {
    (void)data; (void)l;
    locked = true;
}

static void lock_finished(void *data, struct ext_session_lock_v1 *l) {
    (void)data; (void)l;
    /* Refused (another locker holds the session) or taken away. Either way there is nothing to unlock. */
    finished = true;
    status = locked ? 1 : FG_LOCK_CANNOT;
    quit = true;
    if (loop) g_main_loop_quit(loop);
}

static const struct ext_session_lock_v1_listener lock_listener = {lock_locked, lock_finished};

static void unlock(void) {
    if (!lock || !locked) return;
    ext_session_lock_v1_unlock_and_destroy(lock);
    lock = NULL;
    wl_display_roundtrip(display);
    status = FG_LOCK_UNLOCKED;
    quit = true;
    g_main_loop_quit(loop);
}

/* ---- the event source ---- */

typedef struct {
    GSource source;
    gpointer tag;
} WaylandSource;

static gboolean source_prepare(GSource *source, gint *timeout) {
    (void)source;
    *timeout = -1;
    while (wl_display_prepare_read(display) != 0) {
        if (wl_display_dispatch_pending(display) < 0) return TRUE;
    }
    wl_display_flush(display);
    return FALSE;
}

static gboolean source_check(GSource *source) {
    WaylandSource *s = (WaylandSource *)source;
    GIOCondition revents = g_source_query_unix_fd(source, s->tag);
    if (revents & G_IO_IN) {
        if (wl_display_read_events(display) < 0) return TRUE;
    } else {
        wl_display_cancel_read(display);
    }
    return revents & (G_IO_IN | G_IO_HUP | G_IO_ERR);
}

static gboolean source_dispatch(GSource *source, GSourceFunc callback, gpointer data) {
    (void)source; (void)callback; (void)data;
    if (wl_display_dispatch_pending(display) < 0 || wl_display_get_error(display)) {
        g_warning("Lost the Wayland display: %s", g_strerror(wl_display_get_error(display)));
        quit = true;
        g_main_loop_quit(loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static GSourceFuncs source_funcs = {source_prepare, source_check, source_dispatch, NULL, NULL, NULL};

int fg_wayland_run(void) {
    display = wl_display_connect(NULL);
    if (!display) return FG_LOCK_CANNOT;
    wl_list_init(&outputs);
    xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!compositor || !shm || !manager) {
        g_warning("The compositor offers no ext-session-lock-v1");
        return FG_LOCK_CANNOT;
    }
    fg_ui_redraw = redraw_all;
    fg_ui_unlock = unlock;
    lock = ext_session_lock_manager_v1_lock(manager);
    ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
    Output *o;
    wl_list_for_each(o, &outputs, link) create_lock_surface(o);
    wl_display_roundtrip(display);
    if (finished) return status;

    loop = g_main_loop_new(NULL, FALSE);
    WaylandSource *source = (WaylandSource *)g_source_new(&source_funcs, sizeof(WaylandSource));
    source->tag = g_source_add_unix_fd(&source->source, wl_display_get_fd(display), G_IO_IN | G_IO_HUP | G_IO_ERR);
    g_source_attach(&source->source, NULL);
    if (!quit) g_main_loop_run(loop);
    /* A crash or a lost display leaves status other than FG_LOCK_UNLOCKED: the supervisor tries again. */
    if (status != FG_LOCK_UNLOCKED && status != FG_LOCK_CANNOT) return 1;
    return status == FG_LOCK_CANNOT && locked ? 1 : status;
}
