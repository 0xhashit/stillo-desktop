/* Notification banners the pointer rests on, on Xorg (../core/banner-hover.h). */
#ifndef STILLO_X11_BANNERS_H
#define STILLO_X11_BANNERS_H

#include <stdbool.h>
#include <xcb/xcb.h>

typedef struct FgX11Banners FgX11Banners;

FgX11Banners *fg_x11_banners_new(xcb_connection_t *c, xcb_window_t root);
/* Every event: true when it was for dunst's banner window and is used up. */
bool fg_x11_banners_event(FgX11Banners *b, xcb_generic_event_t *event);

#endif
