#ifndef STILLO_X11_GESTURES_H
#define STILLO_X11_GESTURES_H
/* Trackpad swipes and pointer preferences in the Xorg session, through XInput 2.4 and the libinput
 * driver's device properties. */
#include <stdbool.h>
#include <xcb/xcb.h>

typedef struct {
    void *data;
    bool (*overview_open)(void *data);
    void (*toggle_overview)(void *data);
    void (*step_workspace)(void *data, int delta); /* +1: the next workspace */
} FgX11GestureActions;

typedef struct FgX11Gestures FgX11Gestures;
/* Returns NULL when the server has no XInput 2.4 (gestures then stay with the apps). */
FgX11Gestures *fg_x11_gestures_new(xcb_connection_t *, xcb_window_t root, FgX11GestureActions actions);
/* Takes the XInput events it understands: swipes and device hotplug. */
bool fg_x11_gestures_event(FgX11Gestures *, const xcb_generic_event_t *);
void fg_x11_gestures_free(FgX11Gestures *);
#endif
