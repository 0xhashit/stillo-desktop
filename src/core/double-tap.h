/* A double tap of Shift on its own (press and release twice, nothing else in between) opens the agent overlay.
 * Shared by the Wayland compositor and the Xorg window manager; pure logic, tested in tests/double-tap.c. */
#ifndef STILLO_DOUBLE_TAP_H
#define STILLO_DOUBLE_TAP_H
#include <stdbool.h>
#include <stdint.h>

#define FG_TAP_MAX_HOLD_MS 300 /* a tap is shorter than this */
#define FG_TAP_MAX_GAP_MS 400  /* from the first release to the second press */

typedef struct {
    bool down;          /* Shift is held */
    bool clean;         /* nothing else happened since Shift went down */
    bool armed;         /* one clean tap so far */
    uint32_t down_ms;
    uint32_t release_ms;
} FgDoubleTap;

/* Feed every key press and release (and pointer buttons as other_key). True on the second tap's release. */
bool fg_double_tap_key(FgDoubleTap *t, bool is_shift, bool pressed, uint32_t time_ms);
#endif
