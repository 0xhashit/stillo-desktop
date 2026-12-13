/* The desktop background: which picture each display shows, and how it is painted. Shared by the shell, which
 * draws the wallpaper, and Stillo Settings, which previews it. Preferences are in org.stillo.desktop.background. */
#ifndef STILLO_BACKGROUND_H
#define STILLO_BACKGROUND_H

#include <gtk/gtk.h>

#define FG_BACKGROUND_SCHEMA "org.stillo.desktop.background"
/* A picture choice is a file URI, FG_BACKGROUND_DEFAULT for Stillo's own light and dark pair, or
 * FG_BACKGROUND_SOLID for the solid color alone. */
#define FG_BACKGROUND_DEFAULT ""
#define FG_BACKGROUND_SOLID "solid"

typedef enum { FG_FIT_FILL, FG_FIT_FIT, FG_FIT_CENTER, FG_FIT_TILE } FgFit;

/* The background schema, or NULL when it is not installed. */
GSettings *fg_background_settings(void);
/* Whether the session uses the dark variant: any org.gnome.desktop.interface color scheme but prefer-light. */
gboolean fg_background_dark(GSettings *interface);
FgFit fg_background_fit(GSettings *settings);
/* The stored choice for a display (NULL for every display) in one variant. Per-display choices win. */
char *fg_background_choice(GSettings *settings, const char *connector, gboolean dark);
/* The file a choice shows, or NULL for the solid color. A missing file falls back to Stillo's picture. */
char *fg_background_file(const char *choice, gboolean dark);
/* Stillo's own picture for a variant. */
const char *fg_background_builtin(gboolean dark);
void fg_background_color(GSettings *settings, GdkRGBA *color);

/* Paint a w x h logical-pixel display. picture may be scaled down from its file; real_w x real_h is the file's
 * own size, which Center and Tile show at one image pixel per device pixel (monitor_scale device pixels each). */
void fg_background_paint(cairo_t *cr, GdkPixbuf *picture, int real_w, int real_h, FgFit fit,
                         const GdkRGBA *color, double w, double h, double monitor_scale);

#endif
