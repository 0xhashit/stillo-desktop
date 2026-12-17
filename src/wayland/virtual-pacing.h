#ifndef STILLO_VIRTUAL_PACING_H
#define STILLO_VIRTUAL_PACING_H

#include <stdint.h>

/* Some virtual DRM drivers signal a completed flip as soon as the guest's
 * buffer is accepted. Measure completion arrivals on our monotonic clock.
 * The backend's presentation timestamps and flags still go to clients. */
typedef struct {
    int refresh_mhz;
    unsigned fast;
    int64_t previous_us, due_us;
} FgVirtualPacing;

static inline void fg_virtual_present(FgVirtualPacing *p, int refresh_mhz, int64_t now) {
    if (refresh_mhz <= 0 || p->refresh_mhz != refresh_mhz) {
        *p = (FgVirtualPacing){.refresh_mhz = refresh_mhz, .previous_us = now};
        return;
    }
    int64_t period = INT64_C(1000000000) / refresh_mhz;
    if (p->due_us) {
        /* Advance the original deadline to avoid accumulating timer rounding
         * and render time. Drop the guard on idle or a naturally paced flip. */
        if (now >= p->due_us + period / 2) {
            p->due_us = 0;
            p->fast = 0;
        } else if (now >= p->due_us) {
            p->due_us += period;
        }
    } else if (now - p->previous_us < period / 2) {
        if (++p->fast == 4) p->due_us = now + period;
    } else {
        p->fast = 0;
    }
    p->previous_us = now;
}

static inline int fg_virtual_delay_ms(const FgVirtualPacing *p, int refresh_mhz, int64_t now) {
    if (refresh_mhz != p->refresh_mhz || p->due_us <= now) return 0;
    return (int)((p->due_us - now + 999) / 1000);
}

#endif
