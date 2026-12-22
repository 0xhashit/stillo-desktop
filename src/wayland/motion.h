#ifndef STILLO_WAYLAND_MOTION_H
#define STILLO_WAYLAND_MOTION_H
#include "../core/palette.h"
#include "internal.h"

/* How the compositor-drawn overview cards look: the color scheme, and whether the GNOME high-contrast
 * setting asks for opaque paper, full-contrast ink and a thick mark-colored focus outline. */
typedef enum {
    FG_WL_STYLE_DARK = 0,
    FG_WL_STYLE_LIGHT = 1,
    FG_WL_STYLE_CONTRAST_DARK = 2,
    FG_WL_STYLE_CONTRAST_LIGHT = 3,
} FgWlStyle;
typedef struct _cairo_surface cairo_surface_t;
/* The dim veil over the blurred wallpaper and the plain backdrop without one (premultiplied RGBA). */
/* The color theme in use, and whether the desktop is light. */
const FgPalette *fg_wl_colors(bool *light);
void fg_wl_style_backdrop(FgWlStyle style, float veil[4], float fallback[4], bool *blur);
/* An app icon and window title in a pill under a preview. Sizes are logical; scale is the output's. The title
 * and icon sizes decide the pill's height, which fg_wl_label_height tells before it is painted. */
int fg_wl_label_height(int title, int icon);
void fg_wl_label_paint(struct wlr_scene_buffer *, double scale, const char *label, const char *app_id, bool marked,
                       bool minimized, int max_width, int title, int icon, FgWlStyle style, int *width, int *height);
/* The accent ring around a marked preview, gap pixels outside it; outset is how far the ring reaches. */
void fg_wl_ring_paint(struct wlr_scene_buffer *, int width, int height, double scale, int radius, int gap,
                      FgWlStyle style);
/* A line of the given width and colour around (inside false) or along the inside of (inside true) a
 * width x height box with rounded corners. */
void fg_wl_border_paint(struct wlr_scene_buffer *node, int width, int height, double scale, int radius, int line,
                        const double rgba[4], bool inside);
int fg_wl_ring_outset(FgWlStyle style, int gap);
/* The close button on an overview preview: a round disc with the title bar's cross, size by size logical
 * pixels; lit when the pointer is on it. */
void fg_wl_close_paint(struct wlr_scene_buffer *, int size, double scale, bool lit, FgWlStyle style);
int fg_wl_shadow_paint(struct wlr_scene_buffer *, int width, int height, int radius, FgWlStyle style);
struct wlr_texture;
struct wlr_buffer *fg_wl_backdrop_new(struct wlr_texture *, cairo_surface_t **thumb);
/* Window rectangles are in thumbnail pixels: width by (height - label). */
enum { FG_WL_THUMB_CURRENT = 1, FG_WL_THUMB_TARGET = 2 }; /* TARGET: a dragged window would land here */
void fg_wl_workspace_paint(struct wlr_scene_buffer *, int width, int height, double scale, const char *label,
                           const FgRect *windows, int count, unsigned flags, cairo_surface_t *wallpaper,
                           FgWlStyle style);
/* The strip's last place: a "+" that makes a new desktop, drawn the size of a desktop thumbnail. */
void fg_wl_add_paint(struct wlr_scene_buffer *, int width, int height, double scale, bool target, FgWlStyle style);
struct Snapshot;
struct Snapshot *fg_wl_snapshot_new(struct wlr_scene_tree *parent);
void fg_wl_snapshot_destroy(struct Snapshot *);
bool fg_wl_snapshot_update(struct Snapshot *, struct wlr_surface *, struct wlr_box crop, bool send_frame);
void fg_wl_snapshot_place(struct Snapshot *, FgRect destination, float opacity);
/* As fg_wl_snapshot_place, with the corners cut to the given radius (at most 24). */
void fg_wl_snapshot_place_rounded(struct Snapshot *, FgRect destination, float opacity, int radius);
struct wlr_box fg_wl_window_crop(struct Window *);
FgRect fg_wl_dock_target(struct Window *);
FgRect fg_wl_interpolate(FgRect from, FgRect to, double progress);
void fg_wl_request_frames(struct Desktop *);
void fg_wl_motion_cancel(struct Window *);
void fg_wl_motion_cancel_all(struct Desktop *);
void fg_wl_motion_start(struct Window *, bool opening);
bool fg_wl_motion_frame(struct Desktop *, int64_t now);
bool fg_wl_overview_frame(struct Desktop *, int64_t now);
void fg_wl_overview_close(struct Desktop *, struct Window *);
#endif
