#ifndef STILLO_X11_SWITCHER_H
#define STILLO_X11_SWITCHER_H

/* The Alt+Tab window switcher on Xorg: a translucent override-redirect window the window manager paints
 * itself (xcompmgr blends it when it runs), with the keyboard grabbed while the shortcut's modifiers are held. What it
 * lists and how it looks are shared with Wayland (src/core/switcher.h). */

#include "../core/switcher.h"
#include "motion.h"
#include <xcb/xcb.h>

typedef struct {
    xcb_connection_t *connection;
    xcb_window_t root;
    FgX11Renderer *renderer;
    void *data;
    /* Focuses the chosen window (it may be minimized or on another workspace). */
    void (*choose)(void *data, void *window, uint32_t time);
    /* The window's preview: a fresh copy in own, or a borrowed image (a minimized window's last look).
     * NULL when there is none to show. width and height receive the image's size. */
    cairo_surface_t *(*preview)(void *data, void *window, FgX11Snapshot *own, int *width, int *height);
    /* Called once the switcher has gone, before the chosen window is focused. May be NULL. */
    void (*closed)(void *data);
    /* A compositing manager blends the switcher's translucent window. Without one it paints the screen
     * behind itself. */
    bool composited;
} FgX11SwitcherHost;

typedef struct FgX11Switcher FgX11Switcher;

/* Takes the list. area is the work area of the display it shows on; mods are the X modifier bits whose
 * release chooses the selection. Returns NULL when it chose at once (a shortcut without modifiers). */
FgX11Switcher *fg_x11_switcher_open(const FgX11SwitcherHost *host, FgSwitchList *list, FgRect area, uint16_t mods,
                                    uint32_t time);
/* An event while it is open; true when the switcher used it. It may close itself: then *closed is set. */
bool fg_x11_switcher_event(FgX11Switcher *, const xcb_generic_event_t *event, xcb_keysym_t sym, int action,
                           bool *closed);
void fg_x11_switcher_forget(FgX11Switcher **, void *window);
void fg_x11_switcher_close(FgX11Switcher *, bool choose, uint32_t time);

#endif
