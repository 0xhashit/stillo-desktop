/* Drawing helpers both display backends share. They live in src/wayland/card.c, which the compositor's
 * overview uses too; the Xorg window manager is linked into the same stillo-core binary. */
#ifndef STILLO_ART_H
#define STILLO_ART_H

typedef struct _cairo cairo_t;
typedef struct _cairo_surface cairo_surface_t;
typedef struct _PangoLayout PangoLayout;

/* The app's icon as a square ARGB image, pixels wide; cached, so the caller must not destroy it. NULL when none. */
cairo_surface_t *fg_art_app_icon(const char *app_id, int pixels);
/* The app's name from its desktop entry, or NULL. Caller frees. */
char *fg_art_app_name(const char *app_id);
/* An approximate Gaussian blur of an ARGB image, in place. */
void fg_art_blur(cairo_surface_t *, int radius);
/* One line of text in the interface font (Inter by default), ellipsized to width (or unlimited when width < 1).
 * pixels is the font size in device pixels; weight is a PangoWeight. */
PangoLayout *fg_art_text(cairo_t *, const char *text, double pixels, int weight, int width);
#endif
