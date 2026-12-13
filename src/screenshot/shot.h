#ifndef STILLO_SHOT_H
#define STILLO_SHOT_H

/* Stillo Screenshot: capture a screen, a window or a selection, record the screen, mark up the result.
 * All positions are in the logical layout coordinates that GDK uses for monitors. */

#include <gtk/gtk.h>
#include <stdbool.h>

typedef struct {
    GdkRectangle geo;       /* logical */
    double scale;           /* device pixels per logical pixel in image */
    cairo_surface_t *image; /* frozen contents, device scale set to scale */
    char *name;             /* connector name when known (Wayland), else NULL */
} ShotScreen;

typedef struct {
    GdkRectangle box;
    bool focused;
    char *title;
} ShotWindow;

typedef struct {
    GPtrArray *screens;  /* ShotScreen*, in GdkMonitor order */
    GArray *windows;     /* ShotWindow, topmost first */
    int pointer_x, pointer_y;
    bool pointer_known;
} ShotCapture;

typedef enum {
    SHOT_MODE_SCREEN,
    SHOT_MODE_WINDOW,
    SHOT_MODE_SELECTION,
    SHOT_MODE_RECORD_SCREEN,
    SHOT_MODE_RECORD_SELECTION,
} ShotMode;

static inline bool shot_mode_records(ShotMode m) {
    return m == SHOT_MODE_RECORD_SCREEN || m == SHOT_MODE_RECORD_SELECTION;
}

/* capture.c */
bool shot_is_wayland(void);
ShotCapture *shot_capture_take(bool pointer, GError **error);
void shot_capture_free(ShotCapture *c);
/* Renders the given logical box from the capture at the highest scale of the screens it covers. */
cairo_surface_t *shot_capture_crop(ShotCapture *c, GdkRectangle box);
ShotScreen *shot_capture_screen_at(ShotCapture *c, int x, int y);
GdkRectangle shot_rect_intersect(GdkRectangle a, GdkRectangle b);

/* overlay.c: the capture bar and the selection on a frozen screen. */
typedef void (*ShotChosen)(ShotMode mode, GdkRectangle box, const char *output, gpointer data);
void shot_overlay_open(ShotCapture *c, ShotMode mode, bool bar, ShotChosen done, gpointer data);
bool shot_overlay_active(void);
void shot_overlay_close(void);

/* output.c: saving, the clipboard, the floating thumbnail. */
char *shot_save_png(cairo_surface_t *image, GError **error);
void shot_copy_image(GApplication *app, cairo_surface_t *image, const char *path);
void shot_thumbnail_show(GApplication *app, const char *path, bool video, GdkRectangle near);
void shot_play_sound(const char *id);
void shot_reveal(const char *path);
void shot_notify(const char *summary, const char *body);
GdkPixbuf *shot_pixbuf_from_surface(cairo_surface_t *s);

/* Small floating windows (thumbnail, recording pill, countdown): a layer surface on Wayland, a popup on Xorg. */
enum { SHOT_FLOAT_TOP = 1, SHOT_FLOAT_BOTTOM = 2, SHOT_FLOAT_LEFT = 4, SHOT_FLOAT_RIGHT = 8 };
GtkWidget *shot_float_new(GdkMonitor *monitor, unsigned edges, int margin_x, int margin_y, int width, int height);
void shot_float_slide(GtkWidget *window, int dx);
void shot_float_round(GtkWidget *window, int radius);  /* the child fills the window and has these corners */  /* moves it dx pixels right of its resting place */
bool shot_composited(void);

/* editor.c */
void shot_editor_open(GApplication *app, const char *path);

/* record.c */
bool shot_recording(void);
bool shot_record_start(GApplication *app, GdkRectangle box, const char *output, bool audio, GError **error);
void shot_record_stop(void);

/* main.c: preferences */
GSettings *shot_settings(void);
int shot_setting_int(const char *key, int fallback);
bool shot_setting_bool(const char *key, bool fallback);
void shot_setting_set_int(const char *key, int value);
void shot_setting_set_bool(const char *key, bool value);

/* Shared look: the rounded, translucent material of the bar, pill and thumbnail. */
void shot_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r);
void shot_load_css(void);

#endif
