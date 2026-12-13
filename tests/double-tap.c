#include "double-tap.h"
#include <assert.h>
#include <stdio.h>

static bool tap(FgDoubleTap *t, uint32_t at, uint32_t hold) {
    fg_double_tap_key(t, true, true, at);
    return fg_double_tap_key(t, true, false, at + hold);
}

int main(void) {
    FgDoubleTap t = {0};
    assert(!tap(&t, 1000, 80));
    assert(tap(&t, 1200, 80)); /* second tap opens */
    assert(!tap(&t, 1400, 80)); /* a third tap starts over */

    FgDoubleTap slow = {0};
    assert(!tap(&slow, 1000, 80));
    assert(!tap(&slow, 1600, 80)); /* too long a gap: this is a first tap again */
    assert(tap(&slow, 1800, 80));

    FgDoubleTap held = {0};
    assert(!tap(&held, 1000, 500)); /* held too long */
    assert(!tap(&held, 1600, 80));
    assert(tap(&held, 1700, 80));

    FgDoubleTap typed = {0};
    fg_double_tap_key(&typed, true, true, 1000);
    fg_double_tap_key(&typed, false, true, 1050); /* Shift+A */
    fg_double_tap_key(&typed, false, false, 1080);
    assert(!fg_double_tap_key(&typed, true, false, 1100));
    assert(!tap(&typed, 1200, 80)); /* the capital letter did not count as a tap */

    FgDoubleTap between = {0};
    assert(!tap(&between, 1000, 60));
    fg_double_tap_key(&between, false, true, 1100); /* a key between the taps */
    assert(!tap(&between, 1200, 60));

    FgDoubleTap repeat = {0};
    fg_double_tap_key(&repeat, true, true, 1000);
    fg_double_tap_key(&repeat, true, true, 1030); /* repeat while held */
    assert(!fg_double_tap_key(&repeat, true, false, 1060));
    assert(tap(&repeat, 1200, 60));
    puts("double tap: ok");
    return 0;
}
