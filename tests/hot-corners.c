#include "hot-corners.h"
#include <assert.h>
#include <stddef.h>

int main(void) {
    /* One display: all four corners, only at the very corner. */
    FgRect one[] = {{0, 0, 1440, 900}};
    int out = -1;
    assert(fg_corner_at(one, 1, 0, 0, &out) == FG_CORNER_TOP_LEFT && out == 0);
    assert(fg_corner_at(one, 1, 1439.99, 0, &out) == FG_CORNER_TOP_RIGHT);
    assert(fg_corner_at(one, 1, 0, 899, &out) == FG_CORNER_BOTTOM_LEFT);
    assert(fg_corner_at(one, 1, 1439, 899, &out) == FG_CORNER_BOTTOM_RIGHT);
    assert(fg_corner_at(one, 1, 5, 0, &out) == FG_CORNER_NONE);
    assert(fg_corner_at(one, 1, 0, 400, &out) == FG_CORNER_NONE);
    assert(!fg_corner_left(one[0], FG_CORNER_TOP_LEFT, 10, 3) && fg_corner_left(one[0], FG_CORNER_TOP_LEFT, 40, 0));

    /* A tall display beside a shorter one, bottoms aligned: the pointer runs on through the corners they share,
     * but the tall one's top-right corner is still a dead end. */
    FgRect two[] = {{0, 0, 1000, 1200}, {1000, 200, 800, 1000}};
    assert(fg_corner_at(two, 2, 999, 1199, &out) == FG_CORNER_NONE);
    assert(fg_corner_at(two, 2, 1000, 1199, &out) == FG_CORNER_NONE);
    assert(fg_corner_at(two, 2, 1000, 200, &out) == FG_CORNER_NONE);
    assert(fg_corner_at(two, 2, 999, 0, &out) == FG_CORNER_TOP_RIGHT && out == 0);
    assert(fg_corner_at(two, 2, 1799, 200, &out) == FG_CORNER_TOP_RIGHT && out == 1);

    /* Windows leave to the nearer side, fully, and never across a neighbouring display. */
    int dx, dy;
    FgRect l = {100, 100, 400, 300}, r = {900, 100, 400, 300};
    assert(fg_aside_offset(l, one[0], one, 1, &dx, &dy) && l.x + l.width + dx <= 0 && dy == 0);
    assert(fg_aside_offset(r, one[0], one, 1, &dx, &dy) && r.x + dx >= 1440 && dy == 0);
    FgRect near = {700, 300, 250, 300}, beside = {1050, 300, 250, 300};
    assert(fg_aside_offset(near, two[0], two, 2, &dx, &dy) && near.x + near.width + dx <= 0);
    assert(fg_aside_offset(beside, two[1], two, 2, &dx, &dy) && beside.x + dx >= 1800);
    FgRect three[] = {{0, 0, 100, 100}, {100, 0, 100, 100}, {200, 0, 100, 100}}, mid = {110, 10, 50, 50};
    assert(fg_aside_offset(mid, three[1], three, 3, &dx, &dy) && dx == 0 && mid.y + dy >= 100);
    FgRect cross[] = {{100, 100, 100, 100}, {0, 100, 100, 100}, {200, 100, 100, 100}, {100, 0, 100, 100}, {100, 200, 100, 100}};
    assert(!fg_aside_offset((FgRect){110, 110, 20, 20}, cross[0], cross, 5, &dx, &dy));

    /* Pressing again: one display cleared, then everything clears the rest, then everything returns. */
    assert(fg_aside_hides((int[]){2, 1}, (int[]){0, 0}, 2, 1));
    assert(!fg_aside_hides((int[]){2, 0}, (int[]){0, 1}, 2, 1));
    assert(fg_aside_hides((int[]){2, 0}, (int[]){0, 1}, 2, -1));
    assert(!fg_aside_hides((int[]){0, 0}, (int[]){2, 1}, 2, -1));
    /* A window opened over the cleared desktop does not keep the others away. */
    assert(!fg_aside_hides((int[]){1, 0}, (int[]){2, 1}, 2, -1));
    assert(!fg_aside_hides((int[]){0}, (int[]){0}, 1, -1));
    assert(fg_aside_progress(0) == 0 && fg_aside_progress(FG_ASIDE_MS) == 1 && fg_aside_progress(100000) == 1);
    return 0;
}
