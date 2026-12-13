#include "gesture.h"
#include <math.h>

bool fg_swipe_claims(FgGestureFingers want, unsigned fingers) {
    return fingers >= 3 && ((int)fingers == want.overview || (int)fingers == want.workspace);
}

void fg_swipe_begin(FgSwipe *s, FgGestureFingers want, unsigned fingers, int64_t now_us) {
    *s = (FgSwipe){.kind = FG_SWIPE_UNDECIDED, .fingers = fingers, .want = want, .last_us = now_us};
}

bool fg_swipe_update(FgSwipe *s, double dx, double dy, int64_t now_us) {
    bool decided = false;
    if (s->kind == FG_SWIPE_UNDECIDED) {
        s->sx += dx;
        s->sy += dy;
        if (hypot(s->sx, s->sy) < FG_SWIPE_DECIDE_DISTANCE) {
            s->last_us = now_us;
            return false;
        }
        bool horizontal = fabs(s->sx) > fabs(s->sy);
        if (horizontal && (int)s->fingers == s->want.workspace) s->kind = FG_SWIPE_WORKSPACE;
        else if (!horizontal && (int)s->fingers == s->want.overview) s->kind = FG_SWIPE_OVERVIEW;
        else s->kind = FG_SWIPE_IGNORED;
        decided = true;
        /* The travel that decided the direction counts, so the content does not lag the fingers. */
        dx = s->sx;
        dy = s->sy;
    }
    double step = 0;
    if (s->kind == FG_SWIPE_WORKSPACE) step = -dx / FG_SWIPE_WORKSPACE_DISTANCE;
    else if (s->kind == FG_SWIPE_OVERVIEW) step = -dy / FG_SWIPE_OVERVIEW_DISTANCE;
    else return decided;
    s->progress += step;
    double dt = (now_us - s->last_us) / 1e6;
    if (dt > 0.0005 && !decided) {
        /* Touchpads report about every 7-12 ms; smoothing over a few reports keeps one jittery event from
         * deciding the throw. A pause before lifting the fingers lets the velocity decay. */
        double instant = step / dt, keep = exp(-dt / 0.04);
        s->velocity = s->velocity * keep + instant * (1 - keep);
    }
    s->last_us = now_us;
    return decided;
}

int fg_swipe_target(const FgSwipe *s, int lo, int hi) {
    int target;
    /* A flick goes on to the next step in its direction, even from a short travel. */
    if (s->velocity > 1.1) target = (int)floor(s->progress) + 1;
    else if (s->velocity < -1.1) target = (int)ceil(s->progress) - 1;
    else target = (int)lround(s->progress + s->velocity * 0.18);
    /* Never more than one step from where the swipe began (0), whatever the momentum. */
    if (target > 1) target = 1;
    if (target < -1) target = -1;
    if (target < lo) target = lo;
    if (target > hi) target = hi;
    return target;
}

double fg_swipe_resist(double p, double lo, double hi) {
    const double give = 0.18; /* the furthest the content stretches past an end */
    if (p > hi) return hi + give * (1 - 1 / ((p - hi) / give + 1));
    if (p < lo) return lo - give * (1 - 1 / ((lo - p) / give + 1));
    return p;
}

enum { GLIDE_RATE = 22 }; /* per second: about 0.3 s to settle */

void fg_glide_start(FgGlide *g, double from, double velocity, double target, int64_t now_us) {
    /* Cap how hard a throw can push the spring, so it never sails far past the target before settling. */
    if (velocity > 8) velocity = 8;
    if (velocity < -8) velocity = -8;
    *g = (FgGlide){from, velocity, target, now_us};
}

double fg_glide_at(const FgGlide *g, int64_t now_us, bool *done) {
    double t = (now_us - g->start_us) / 1e6;
    if (t < 0) t = 0;
    double c1 = g->from - g->target, c2 = g->velocity + GLIDE_RATE * c1, e = exp(-GLIDE_RATE * t);
    double x = g->target + (c1 + c2 * t) * e;
    double v = (c2 - GLIDE_RATE * (c1 + c2 * t)) * e;
    *done = (fabs(x - g->target) < 0.002 && fabs(v) < 0.05) || t > 1.5;
    return *done ? g->target : x;
}
