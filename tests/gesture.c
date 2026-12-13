#include "gesture.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static const FgGestureFingers three = {3, 3};

/* Feeds a steady swipe: count reports of (dx, dy) every 10 ms, starting at *now. */
static void drag(FgSwipe *s, double dx, double dy, int count, int64_t *now) {
    for (int i = 0; i < count; ++i) {
        *now += 10000;
        fg_swipe_update(s, dx, dy, *now);
    }
}

static void claims(void) {
    assert(fg_swipe_claims(three, 3));
    assert(!fg_swipe_claims(three, 4));
    assert(!fg_swipe_claims(three, 2));
    assert(fg_swipe_claims((FgGestureFingers){4, 3}, 4));
    assert(!fg_swipe_claims((FgGestureFingers){0, 0}, 3));
}

static void decides_direction(void) {
    FgSwipe s;
    int64_t now = 0;
    fg_swipe_begin(&s, three, 3, now);
    assert(!fg_swipe_update(&s, -5, 1, now += 10000));
    assert(s.kind == FG_SWIPE_UNDECIDED && s.progress == 0);
    assert(fg_swipe_update(&s, -12, 2, now += 10000));
    assert(s.kind == FG_SWIPE_WORKSPACE);
    /* The travel before the decision counts: 17 units left. */
    assert(fabs(s.progress - 17 / FG_SWIPE_WORKSPACE_DISTANCE) < 1e-9);

    fg_swipe_begin(&s, three, 3, now);
    fg_swipe_update(&s, 1, -20, now += 10000);
    assert(s.kind == FG_SWIPE_OVERVIEW && s.progress > 0); /* up opens */

    /* Workspaces on four fingers: a three-finger sideways swipe is not ours. */
    fg_swipe_begin(&s, (FgGestureFingers){3, 4}, 3, now);
    fg_swipe_update(&s, 30, 0, now += 10000);
    assert(s.kind == FG_SWIPE_IGNORED);
    drag(&s, 30, 0, 5, &now);
    assert(s.progress == 0);
}

static void follows_and_settles(void) {
    FgSwipe s;
    int64_t now = 0;
    /* A slow drag past halfway and a pause: settles on the next workspace. */
    fg_swipe_begin(&s, three, 3, now);
    drag(&s, -8, 0, 30, &now); /* 240 units */
    drag(&s, 0, 0, 20, &now);  /* hold still for 0.2 s */
    assert(s.progress > 0.5 && fabs(s.velocity) < 0.1);
    assert(fg_swipe_target(&s, -1, 1) == 1);

    /* A slow drag short of halfway snaps back. */
    fg_swipe_begin(&s, three, 3, now);
    drag(&s, -4, 0, 30, &now); /* 120 units */
    drag(&s, 0, 0, 20, &now);
    assert(fg_swipe_target(&s, -1, 1) == 0);

    /* A short quick flick still goes on: momentum. */
    fg_swipe_begin(&s, three, 3, now);
    drag(&s, -20, 0, 5, &now); /* 100 units in 50 ms */
    assert(s.progress < 0.3 && s.velocity > 1.1);
    assert(fg_swipe_target(&s, -1, 1) == 1);

    /* Dragged most of the way, then flicked back: returns. */
    fg_swipe_begin(&s, three, 3, now);
    drag(&s, -10, 0, 33, &now);
    drag(&s, 25, 0, 4, &now);
    assert(s.progress > 0.4 && s.velocity < -1.1);
    assert(fg_swipe_target(&s, -1, 1) == 0);

    /* At the last workspace there is nowhere to go. */
    fg_swipe_begin(&s, three, 3, now);
    drag(&s, -20, 0, 20, &now);
    assert(fg_swipe_target(&s, -1, 0) == 0);
    /* Never more than one step, however hard the throw. */
    assert(fg_swipe_target(&s, -3, 3) == 1);
}

static void resists_and_glides(void) {
    assert(fg_swipe_resist(0.5, 0, 1) == 0.5);
    double past = fg_swipe_resist(1.5, 0, 1), far = fg_swipe_resist(5, 0, 1);
    assert(past > 1 && past < 1.18 && far > past && far < 1.18);
    assert(fg_swipe_resist(-0.5, 0, 1) < 0 && fg_swipe_resist(-0.5, 0, 1) > -0.18);

    FgGlide g;
    bool done = false;
    fg_glide_start(&g, 0.6, 2.0, 1.0, 0);
    double previous = 0.6;
    int64_t t = 0;
    while (!done) {
        t += 8000;
        double x = fg_glide_at(&g, t, &done);
        assert(x >= previous - 1e-9 && x <= 1.0 + 1e-9); /* moving the finger's way, no overshoot here */
        previous = x;
    }
    assert(previous == 1.0 && t < 600000);
    /* The first frame keeps the finger's speed. */
    fg_glide_start(&g, 0.0, 3.0, 1.0, 0);
    double first = fg_glide_at(&g, 8000, &done);
    assert(first > 0.02);
}

int main(void) {
    claims();
    decides_direction();
    follows_and_settles();
    resists_and_glides();
    puts("gesture tests passed");
    return 0;
}
