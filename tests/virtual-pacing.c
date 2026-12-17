/* Simulate virtual page flips on a monotonic clock. No wall-clock sleeps. */
#include <glib.h>
#include "../src/wayland/virtual-pacing.h"

static void continuous(int refresh_mhz) {
    FgVirtualPacing p = {0};
    int64_t now = 1000000, start = now;
    int64_t period = INT64_C(1000000000) / refresh_mhz;
    int frames = 0;
    while (now - start < 3500000) {
        fg_virtual_present(&p, refresh_mhz, now);
        ++frames;
        int delay = fg_virtual_delay_ms(&p, refresh_mhz, now);
        if (frames <= 4) {
            g_assert_cmpint(delay, ==, 0);
        } else {
            g_assert_cmpint(delay, >, 0);
            int64_t wake = now + 1000 * delay;
            int64_t target = start + 4 * 577 + (frames - 4) * period;
            g_assert_cmpint(wake, >=, target);
            g_assert_cmpint(wake - target, <, 1000);
        }
        /* Reproduce a 1,733 Hz virtual display and Wayland's whole-ms timer. */
        now += 1000 * delay + 577;
    }
    int expected = (3500000 - 4 * 577 + period - 1) / period;
    g_assert_cmpint(frames - 4, ==, expected);
    g_print("%.2f Hz, %d flips in 3.5 s including detection\n", refresh_mhz / 1000., frames);
}

int main(void) {
    continuous(59940);
    continuous(75000);
    continuous(120000);
    continuous(144000);

    FgVirtualPacing p = {0};
    int64_t now = 1000000;
    /* A normal backend, including short bursts, stays in charge. */
    for (int i = 0; i < 80; ++i) {
        now += i % 4 == 0 ? 500 : 13333;
        fg_virtual_present(&p, 75000, now);
        g_assert_cmpint(fg_virtual_delay_ms(&p, 75000, now), ==, 0);
    }
    for (int i = 0; i < 4; ++i) fg_virtual_present(&p, 75000, now += 500);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 75000, now), ==, 14);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 75000, now + 5000), ==, 9);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 75000, now + 14000), ==, 0);
    /* Immediate bypass on a mode switch or while the guard is disabled. */
    g_assert_cmpint(fg_virtual_delay_ms(&p, 60000, now), ==, 0);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 0, now), ==, 0);
    fg_virtual_present(&p, 75000, now += 26000);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 75000, now), ==, 0);
    for (int i = 0; i < 4; ++i) fg_virtual_present(&p, 75000, now += 500);
    fg_virtual_present(&p, 60000, now += 500);
    g_assert_cmpint(fg_virtual_delay_ms(&p, 60000, now), ==, 0);
    for (int i = 0; i < 10; ++i) {
        fg_virtual_present(&p, 0, now += 500);
        g_assert_cmpint(fg_virtual_delay_ms(&p, 0, now), ==, 0);
    }
    return 0;
}
