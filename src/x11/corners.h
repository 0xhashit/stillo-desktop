/* Hot corners on Xorg (../core/hot-corners.h). */
#ifndef STILLO_X11_CORNERS_H
#define STILLO_X11_CORNERS_H

#include "../core/stillo.h"
#include <xcb/xcb.h>

typedef struct FgX11Corners FgX11Corners;

/* run performs an action for a corner of the given display, unless something there rules it out. */
FgX11Corners *fg_x11_corners_new(xcb_connection_t *c, xcb_window_t root,
                                 void (*run)(void *data, int action, FgRect display), void *data);
/* After a change of displays or of the corners' settings. */
void fg_x11_corners_arrange(FgX11Corners *, const FgRect *displays, int count);
/* Keep the corners just above this window, the topmost one that is managed: over the panel and every app, under
 * menus and the lock screen. */
void fg_x11_corners_stack(FgX11Corners *, xcb_window_t above);
int fg_x11_corners_count(const FgX11Corners *);
/* Every event: true when it was for a corner and is used up. */
bool fg_x11_corners_event(FgX11Corners *, xcb_generic_event_t *event);
void fg_x11_corners_free(FgX11Corners *);

#endif
