#include "double-tap.h"

bool fg_double_tap_key(FgDoubleTap *t, bool is_shift, bool pressed, uint32_t time_ms) {
    if (!is_shift) {
        /* Typing a capital letter (Shift held with a key) or any other key cancels the gesture. */
        if (pressed) {
            t->clean = false;
            t->armed = false;
        }
        return false;
    }
    if (pressed) {
        if (t->down) return false; /* key repeat, or the other Shift */
        if (t->armed && time_ms - t->release_ms > FG_TAP_MAX_GAP_MS) t->armed = false;
        t->down = true;
        t->clean = true;
        t->down_ms = time_ms;
        return false;
    }
    if (!t->down) return false;
    t->down = false;
    if (!t->clean || time_ms - t->down_ms > FG_TAP_MAX_HOLD_MS) {
        t->armed = false;
        return false;
    }
    if (t->armed) {
        t->armed = false;
        return true;
    }
    t->armed = true;
    t->release_ms = time_ms;
    return false;
}
