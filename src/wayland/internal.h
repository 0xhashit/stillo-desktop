#ifndef STILLO_WAYLAND_INTERNAL_H
#define STILLO_WAYLAND_INTERNAL_H

#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif
#include "../core/stillo.h"
#include "../core/session.h"
#include "virtual-pacing.h"
#include <stdbool.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/xwayland.h>

struct Desktop;
struct Window {
    struct Desktop *desktop;
    struct wl_list link;
    struct wlr_xdg_toplevel *xdg;
    struct wlr_xwayland_surface *x11;
    struct wlr_scene_tree *tree;
    bool mapped, fixed, minimized;
    unsigned workspace;
    FgZone zone;
    /* Moved off its display by "show desktop" (aside.c), and the slide there or back: while it runs, the
     * node is drawn (slide_x, slide_y) away from the window's place. */
    bool aside, sliding;
    int slide_x, slide_y, slide_from_x, slide_from_y, slide_to_x, slide_to_y;
    int64_t slide_start;
    struct WindowMotion *motion;
    struct Toplevel *toplevel;
    struct wl_listener minimize;
    FgRect restore;
    /* A restored window's saved box, offered again until the client takes it. */
    FgRect wanted;
    int settle;
    uint32_t settle_serial;
    struct wl_listener settle_commit;
    struct wl_listener map, unmap, destroy, move, resize, maximize, fullscreen;
    struct wl_listener commit;  // xdg: answers the initial commit with the first configure
    struct wl_listener associate, dissociate, configure, geometry;
    /* Picture in picture (pip.c): pinned above the others on every workspace, in a corner. */
    bool pip;
    FgPipCorner pip_corner;
    FgRect pip_restore;
    struct wl_listener window_menu, request_above;
    struct wl_listener x_activate;  // _NET_ACTIVE_WINDOW from an X11 app
    /* Title bar (decor.c) for apps that draw no frame: the window's node sits at the top of the bar and
     * the app's surfaces (content) sit bar pixels lower. fg_wl_geometry and fg_wl_place use the whole frame. */
    struct Decor *decor;
    struct wlr_xdg_toplevel_decoration_v1 *xdg_decor;
    struct wl_listener decor_mode, decor_destroy;
    struct wlr_scene_tree *content;
    int bar;
    uint64_t opened; /* when it first mapped, in map order: the switcher can list windows in that order */
};

struct Panel {
    struct Desktop *desktop;
    struct wl_list link;
    struct wlr_scene_layer_surface_v1 *scene;
    struct wlr_layer_surface_v1 *surface;
    bool mapped;
    struct wl_listener commit, destroy, map, unmap;
};

struct Monitor {
    struct Desktop *desktop;
    struct wlr_output *output;
    struct wlr_scene_output *scene;
    struct wlr_box usable;
    struct wl_list link;
    bool lock_frame_queued, lock_presented;
    uint32_t lock_frame_seq;
    bool lock_dark;                 /* turned off by the lock screen after a while without input */
    struct wlr_output_mode *dark_mode; /* the mode to light it with again, or the custom size below */
    int dark_width, dark_height, dark_refresh;
    bool dock_known;                /* a DockOverlap was sent for this output */
    int dock_reach;                 /* its reach: how close to the screen edge a window comes over the dock */
    struct wl_listener frame, destroy, request, present;
    struct wl_listener virtual_present;
    struct wl_event_source *frame_timer;
    FgVirtualPacing pacing;
    bool frame_delayed;
};

struct Desktop {
    FgSession *restore;
    struct wl_event_source *session_timer;
    struct wl_event_source *tray_source;
    struct wl_listener xwayland_ready, xwayland_cursor;
    struct wlr_xwayland *xwayland_server;
    pid_t tray_pid;
    int tray_fd;
    bool tray_focus;
    struct wlr_output_manager_v1 *output_manager;
    struct wlr_foreign_toplevel_manager_v1 *toplevel_manager;
    struct wl_list monitors;
    struct wl_listener output_test, output_apply;
    bool changing_outputs;
    struct Overview *overview;
    struct Switcher *switcher; /* switcher.c: the Alt+Tab panel while its keys are held */
    struct wlr_scene_tree *switcher_tree; /* above everything but the lock screen */
    struct Gestures *gestures; /* gestures.c: trackpad swipes */
    bool locked, lock_sent;
    struct wlr_session_lock_v1 *lock;
    struct wlr_scene_tree *normal_tree, *overview_tree, *overview_panels, *lock_tree;
    struct wlr_output *overview_output;
    struct wl_list lock_surfaces;
    struct wl_listener new_lock, lock_surface, unlock, lock_destroy;
    struct wl_event_source *relock_timer; /* restarts a locker that died while locked */
    struct wl_event_source *dark_timer;   /* turns the displays off while locked, after lock-display-off */
    int dark_after;                       /* seconds; 0 keeps them on */
    bool dark;
    struct wl_display *display;
    struct wlr_backend *backend;
    struct wlr_session *session;  // NULL when nested in another display server
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_compositor *compositor;
    struct wl_listener renderer_lost;
    struct wlr_output_layout *layout;
    struct wlr_scene_output_layout *scene_layout;
    struct wlr_scene *scene;
    struct wlr_scene_tree *layers[4], *windows, *fullscreen;
    struct wlr_scene_tree *popups;  // menus of app windows, above the top layer (bar and dock)
    struct wlr_scene_tree *pinned;  // picture-in-picture windows, above fullscreen ones
    struct Window *menu_window;     // the window whose menu stillo-window-menu shows
    struct wl_event_source *menu_source;
    struct wlr_scene_tree *workspace_windows[FG_WORKSPACES_MAX], *workspace_fullscreen[FG_WORKSPACES_MAX];
    struct wlr_scene_tree *snap_preview;
    FgZone preview_zone;
    FgWorkspaces ws;
    FgBindings bindings;
    int64_t bindings_loaded;
    struct wlr_keyboard_shortcuts_inhibit_manager_v1 *shortcut_inhibits;
    struct wl_listener new_inhibitor;
    struct wlr_seat *seat;
    struct wlr_cursor *cursor;
    struct wlr_xcursor_manager *xcursors;
    struct wl_list views, panels, keyboards;
    struct Window *focused, *drag;
    struct Panel *keyboard_panel;
    double drag_x, drag_y;
    bool bar_press;             /* left button went down on the top bar: a drag below it moves the window there */
    double bar_x, bar_y;
    FgRect drag_box;
    uint32_t resize_edges, swallowed_button;
    double press_origin_x, press_origin_y; /* layout position of the surface a held button went to */
    /* Pointer motion held back from a client that stopped reading (input.c): sent before its next button. */
    bool motion_owed, skip_pointer_frame;
    struct wlr_surface *owed_surface;
    double owed_sx, owed_sy;
    /* When a button last went down on a layer surface (a notification banner, a shell panel): an app may
     * come forward on its own request shortly after (activation.c). */
    int64_t layer_press_usec;
    /* When a button last went down on an app window or Enter was pressed: an app it hands work to (a file
     * manager or browser that is already running) may come forward shortly after (activation.c). */
    int64_t window_press_usec;
    unsigned placements;
    struct wl_listener output, layout_change, input, xdg_toplevel, xdg_popup, xwayland, layer;
    struct wl_listener new_decoration;
    struct wl_listener motion, absolute, button, axis, frame, set_cursor, set_selection, set_primary_selection;
    struct wl_listener set_cursor_shape;
    /* Games and 3D apps: raw relative motion and locked or confined pointers (constraints.c). */
    struct wlr_relative_pointer_manager_v1 *relative_pointer;
    struct wlr_pointer_constraints_v1 *pointer_constraints;
    struct wlr_pointer_constraint_v1 *constraint; /* the active one, if any */
    struct wl_listener new_constraint, constraint_pointer_focus, constraint_keyboard_focus;
    bool have_absolute;
    double last_abs_x, last_abs_y; /* last layout position an absolute device (a VM tablet) reported */
};

static inline void watch(struct wl_signal *signal, struct wl_listener *listener,
                         wl_notify_func_t fn) {
    listener->notify = fn;
    wl_signal_add(signal, listener);
}

void fg_wl_lock_init(struct Desktop *);
void fg_wl_text_input_init(struct Desktop *);
void fg_wl_text_input_finish(void);
void fg_wl_text_input_arrange(void);
bool fg_wl_text_input_visible(const struct wl_client *, const struct wl_global *);
bool fg_wl_text_input_key(struct wlr_keyboard *, struct wlr_keyboard_key_event *);
bool fg_wl_text_input_modifiers(struct wlr_keyboard *);
bool fg_wl_lock_activity(struct Desktop *); /* input while locked; true when it woke dark displays */
void fg_wl_damage_whole(struct Monitor *);
void fg_wl_tray_ready(struct wl_listener *, void *);
void fg_wl_tray_stop(struct Desktop *);
void fg_wl_lock_arrange(struct Desktop *);
void fg_wl_lock_present(struct wl_listener *, void *);
bool fg_wl_is_lock_surface(struct Desktop *, struct wlr_surface *);
bool fg_wl_on_search(struct Desktop *, struct wlr_surface *);
void fg_wl_output_management_init(struct Desktop *);
void fg_wl_publish_outputs(struct Desktop *);
void fg_wl_layout_changed(struct Desktop *);
void fg_wl_restack_panels(struct Desktop *);
void fg_wl_toplevels_init(struct Desktop *);
void fg_wl_toplevels_finish(void);
void fg_wl_toplevels_renderer_changed(struct Desktop *);
void fg_wl_toplevel_map(struct Window *);
void fg_wl_toplevel_unmap(struct Window *);
void fg_wl_toplevel_sync(struct Window *);
void fg_wl_toplevel_output_gone(struct Desktop *, struct wlr_output *);
bool fg_wl_toplevel_icon(struct Window *, FgRect *);
void fg_wl_overview_toggle(struct Desktop *);
/* switcher.c: the Alt+Tab window switcher. open takes the modifiers that keep it open (WLR_MODIFIER_*). */
void fg_wl_switcher_open(struct Desktop *, bool single_app, bool backwards, uint32_t mods);
/* A key pressed while it is open; action is the shortcut the key would run, or -1. */
void fg_wl_switcher_key(struct Desktop *, uint32_t sym, int action, bool shift);
void fg_wl_switcher_modifiers(struct Desktop *, uint32_t mods); /* commits once the held modifiers are released */
bool fg_wl_switcher_pointer(struct Desktop *);                  /* true when the pointer is over the panel */
bool fg_wl_switcher_button(struct Desktop *, bool pressed);      /* true when it took the click */
void fg_wl_switcher_forget(struct Desktop *, struct Window *gone);
void fg_wl_switcher_cancel(struct Desktop *);
bool fg_wl_switcher_frame(struct Desktop *, int64_t now);
const char *fg_wl_toplevel_profile(struct Window *); /* STILLO_APP_PROFILE of its process, or NULL */
void fg_wl_test_key(struct Desktop *, const char *name, bool pressed); /* lab FIFO only */
void fg_wl_overview_end(struct Desktop *, struct Window *chosen);
bool fg_wl_overview_on_output(struct Desktop *, struct wlr_output *); /* the open overview covers it */
void fg_wl_overview_forget(struct Desktop *, struct Window *gone);
void fg_wl_overview_search_ready(struct Desktop *);
bool fg_wl_overview_queue_text(struct Desktop *, struct wlr_keyboard *, uint32_t sym, uint32_t code, uint32_t time);
void fg_wl_overview_click(struct Desktop *);
void fg_wl_overview_hover(struct Desktop *); /* pointer moved over the overview */
void fg_wl_overview_release(struct Desktop *);
void fg_wl_test_pointer(struct Desktop *, double x, double y); /* lab FIFO only */
void fg_wl_test_button(struct Desktop *, bool pressed); /* left button released: ends a preview drag */
/* The agent's desktop control (interop.c): a button by its Linux code, and a keysym on the virtual keyboard,
 * with Shift when the keymap has it only on the second level. False when the keymap has no key for it. */
void fg_wl_virtual_button(struct Desktop *, uint32_t button, bool pressed);
bool fg_wl_virtual_keysym(struct Desktop *, uint32_t sym, bool pressed);
void fg_wl_overview_key(struct Desktop *, uint32_t sym, bool shift);
bool fg_wl_overview_action(struct Desktop *, int action);
/* A swipe drives the overview: begin returns its openness (0..1), or -1 when there is no overview to follow. */
double fg_wl_overview_follow_begin(struct Desktop *);
bool fg_wl_overview_shown(struct Desktop *); /* open and not on its way out */
void fg_wl_overview_follow(struct Desktop *, double progress);
void fg_wl_overview_follow_end(struct Desktop *, bool open, double velocity);
void fg_wl_gestures_init(struct Desktop *);
void fg_wl_gestures_finish(struct Desktop *);
void fg_wl_gestures_add_pointer(struct Desktop *, struct wlr_input_device *);
bool fg_wl_gestures_frame(struct Desktop *, int64_t now);
/* Ends a workspace swipe at once, where it is; for anything else that switches or rearranges workspaces. */
void fg_wl_gestures_cancel(struct Desktop *);
void fg_wl_session_start(struct Desktop *);
void fg_wl_session_stop(struct Desktop *);
const FgSavedWindow *fg_wl_session_claim(struct Window *);
void fg_wl_session_place(struct Window *, const FgSavedWindow *);
void fg_wl_session_forget(struct Window *);
void fg_wl_new_xdg_toplevel(struct wl_listener *, void *);
void fg_wl_new_xdg_popup(struct wl_listener *, void *);
void fg_wl_new_xwindow(struct wl_listener *, void *);
void fg_wl_setup_input(struct Desktop *);
void fg_wl_shutdown_input(struct Desktop *);
void fg_wl_interop_init(struct Desktop *);
void fg_wl_gamma_init(struct Desktop *); /* gamma.c: Night Light tables */
void fg_wl_corners_attach(struct Window *);
void fg_wl_corners_detach(struct Window *);
void fg_wl_corners_refresh(struct Window *);
/* decor.c: title bars for X11 apps without a frame of their own; card.c paints them. */
enum { FG_DECOR_HEIGHT = 34, FG_DECOR_BUTTON = 24, FG_DECOR_GAP = 8, FG_DECOR_MARGIN = 10 };
typedef enum { FG_DECOR_NONE, FG_DECOR_MINIMIZE, FG_DECOR_MAXIMIZE, FG_DECOR_CLOSE } FgDecorButton;
void fg_wl_decor_attach(struct Window *);
void fg_wl_new_decoration(struct wl_listener *, void *);
void fg_wl_decor_configure(struct Window *);
void fg_wl_decor_forget(struct Window *);
void fg_wl_decor_detach(struct Window *);
/* Shows, hides and repaints the bar after a change of state, size, title or focus. */
void fg_wl_decor_refresh(struct Window *);
void fg_wl_decor_recolor(void);
/* Pointer over, pressed on, moved with or released from a title bar; each returns true when it took the event. */
bool fg_wl_decor_motion(struct Desktop *);
bool fg_wl_decor_press(struct Desktop *, uint32_t time);
bool fg_wl_decor_release(struct Desktop *);
FgRect fg_wl_titlebar_button(int width, FgDecorButton);
void fg_wl_titlebar_paint(struct wlr_scene_buffer *, int width, double scale, const char *title, bool active,
                          bool maximized, bool rounded, FgDecorButton hover, FgDecorButton pressed);
/* sync.c: explicit GPU sync (linux-drm-syncobj-v1), and extra scene nodes that show a client's buffer. */
void fg_wl_renderer_lost(struct Desktop *); /* lab hook: act as if the GPU had been reset */
void fg_wl_sync_init(struct wl_display *, struct wlr_backend *, struct wlr_renderer *);
void fg_wl_show_surface_buffer(struct wlr_scene_buffer *, struct wlr_surface *, const pixman_region32_t *damage);
struct wlr_scene_buffer *fg_wl_surface_buffer_node(struct wlr_scene_tree *parent, struct wlr_surface *);
/* borders.c: the coloured line around windows of an app profile that has a border colour. */
void fg_wl_borders_attach(struct Window *);
void fg_wl_borders_detach(struct Window *);
void fg_wl_borders_refresh(struct Window *);
void fg_wl_borders_refresh_all(void);
void fg_wl_borders_finish(void);
struct wlr_surface *fg_wl_corner_surface(struct wlr_scene_buffer *, double *sx, double *sy);
void fg_wl_interop_finish(void);
/* globalkeys.c: key combinations an app may use while another has the focus (Stillo's GlobalShortcuts portal). */
void fg_wl_global_keys_init(struct Desktop *);
void fg_wl_global_keys_finish(void);
bool fg_wl_global_keys_visible(const struct wl_client *, const struct wl_global *);
void fg_wl_global_keys_key(struct Desktop *, struct wlr_keyboard *, uint32_t keycode, bool pressed, uint32_t time_msec);
void fg_wl_new_inhibitor(struct wl_listener *, void *);
void fg_wl_constraints_init(struct Desktop *);
void fg_wl_constraints_finish(struct Desktop *);
void fg_wl_constraint_update(struct Desktop *);
/* Sends raw relative motion to the focused client and limits the pointer move (dx, dy) to what the active
 * constraint allows: none while locked, inside the region while confined. True while a constraint is active;
 * (ox, oy) is then the layout position of the constrained surface. */
bool fg_wl_constrain_motion(struct Desktop *, uint32_t time_msec, double rel_dx, double rel_dy,
                            double unaccel_dx, double unaccel_dy, double *dx, double *dy, double *ox, double *oy);
void fg_wl_focus(struct Desktop *, struct Window *);
void fg_wl_activate(struct Window *, bool active);
void fg_wl_minimize(struct Window *, bool minimized, bool animate);
void fg_wl_enter(struct Desktop *, struct wlr_surface *);
void fg_wl_refocus(struct Desktop *);
struct wlr_surface *fg_wl_surface(struct Window *);
FgRect fg_wl_geometry(struct Window *);
FgRect fg_wl_area(struct Desktop *, double x, double y, bool usable);
void fg_wl_place(struct Window *, FgRect);
void fg_wl_snap(struct Window *, FgZone zone, double x, double y);
void fg_wl_restore(struct Window *);
void fg_wl_move_to_output(struct Window *, struct wlr_output *);
unsigned fg_wl_shared_edges(struct Desktop *, double x, double y);
void fg_wl_snap_preview(struct Desktop *, FgZone zone, double x, double y, struct Window *above);
struct wlr_scene_tree *fg_wl_window_layer(struct Window *, bool fullscreen);
bool fg_wl_on_workspace(struct Window *);
void fg_wl_dock_overlap_update(struct Monitor *);
/* The dock's surface on this output, with the room its icons grow into, also while the dock is hidden. */
bool fg_wl_dock_box(struct Monitor *, struct wlr_box *box, uint32_t *anchor);
void fg_wl_activation_init(struct Desktop *);
void fg_wl_activation_clear(struct Desktop *);
void fg_wl_activation_finish(struct Desktop *);
bool fg_wl_activation_allowed(struct Desktop *, bool known, bool trusted, bool own_surface);
struct Window *fg_wl_window_for_surface(struct Desktop *, struct wlr_surface *);
void fg_wl_workspaces_init(struct Desktop *);
void fg_wl_switch_workspace(struct Desktop *, unsigned workspace);
void fg_wl_move_to_workspace(struct Window *, unsigned workspace);
void fg_wl_sync_workspace_count(struct Desktop *);
/* Slides workspaces sideways during a swipe: from shows at -offset widths, its neighbours beside it.
 * An offset of 0 puts every workspace back and shows only the current one. */
void fg_wl_workspace_slide(struct Desktop *, unsigned from, double offset, int width);
void fg_wl_begin_drag(struct Window *, uint32_t edges);
/* aside.c: show desktop. shown: mapped, not minimized and not aside (its workspace may still be another). */
bool fg_wl_shown(struct Window *);
int fg_wl_output_boxes(struct Desktop *, FgRect *out, int max);
void fg_wl_aside_toggle(struct Desktop *, bool one_display);
void fg_wl_aside_return(struct Window *); /* it and the others of its display slide back */
void fg_wl_aside_return_all(struct Desktop *); /* at once, for the overview and changed displays */
void fg_wl_aside_settle(struct Window *);
void fg_wl_aside_forget(struct Window *);
bool fg_wl_aside_frame(struct Desktop *, int64_t now);
void fg_wl_hot_corners_motion(struct Desktop *); /* hotcorners.c: after every pointer move */
void fg_wl_run_action(struct Desktop *, int action);
void fg_wl_pointer_refresh(struct Desktop *); /* what is under a pointer that did not move */
void fg_wl_pip(struct Window *, bool on);
void fg_wl_pip_settle(struct Window *);
FgRect fg_wl_pip_adjust(struct Window *, FgRect requested);
void fg_wl_pip_commit(struct Window *);
void fg_wl_pip_watch(struct Window *);
void fg_wl_pip_forget(struct Window *);
void fg_wl_pip_mapped(struct Window *);
#endif
