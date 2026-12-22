#ifndef STILLO_X11_DECOR_H
#define STILLO_X11_DECOR_H

// Title bars the Xorg window manager draws for apps that bring no frame of their own (xterm, Qt and
// other toolkits): a separate window kept directly above the app, never a parent of it.

#include "../core/palette.h"
#include "../core/stillo.h"
#include <stdbool.h>
#include <xcb/xcb.h>

enum { FG_DECOR_HEIGHT = 34 };
typedef enum { FG_DECOR_NONE, FG_DECOR_MINIMIZE, FG_DECOR_MAXIMIZE, FG_DECOR_CLOSE } FgDecorButton;

typedef struct {
    xcb_window_t bar;
    bool shown, rounded;
    FgRect box;
    FgDecorButton hover, pressed;
} FgX11Decor;

void fg_x11_decor_setup(xcb_connection_t *connection, xcb_screen_t *screen, bool has_shape);
/* Colors follow the light or dark appearance; the font is the interface font, in bold. */
void fg_x11_decor_style(bool dark, const FgPalette *palette, const char *font);
void fg_x11_decor_create(FgX11Decor *decor);
void fg_x11_decor_destroy(FgX11Decor *decor);
/* Put the bar on top of the app's rect, or hide it. */
void fg_x11_decor_place(FgX11Decor *decor, FgRect client, bool show, bool rounded);
void fg_x11_decor_draw(FgX11Decor *decor, const char *title, bool active, bool maximized);
FgDecorButton fg_x11_decor_button_at(const FgX11Decor *decor, int x, int y);

/* The subtle coloured line around a window of an app profile (src/core/profile-style.h): one shaped window
 * that ignores the pointer, kept directly above the app and its title bar. */
typedef struct {
    xcb_window_t window;
    bool shown, inside;
    FgRect box; /* the visible window it surrounds */
    uint32_t color;
    int radius;
} FgX11Ring;

/* Show the line around (or, when inside, along the inside of) the visible window rect, or hide it. */
void fg_x11_ring_place(FgX11Ring *ring, FgRect visible, bool show, uint32_t color, int radius, bool inside);
void fg_x11_ring_destroy(FgX11Ring *ring);

#endif
