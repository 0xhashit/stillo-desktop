#include "stillo.h"
#include <assert.h>
#include <string.h>

static bool same(FgRect a, FgRect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static FgSnapRules defaults(void) {
    FgSnapRules r = {.distance = 18, .seam = 3};
    r.zone[FG_HOT_LEFT] = FG_ZONE_LEFT;
    r.zone[FG_HOT_RIGHT] = FG_ZONE_RIGHT;
    r.zone[FG_HOT_TOP] = FG_ZONE_MAXIMIZE;
    r.zone[FG_HOT_TOP_LEFT] = FG_ZONE_TOP_LEFT;
    r.zone[FG_HOT_TOP_RIGHT] = FG_ZONE_TOP_RIGHT;
    r.zone[FG_HOT_BOTTOM_LEFT] = FG_ZONE_BOTTOM_LEFT;
    r.zone[FG_HOT_BOTTOM_RIGHT] = FG_ZONE_BOTTOM_RIGHT;
    return r;
}

static void halves_and_zones(void) {
    FgRect area = {-1025, 36, 1025, 720};
    FgRect left = fg_snap_half(area, 0), right = fg_snap_half(area, 1);
    assert(left.x == area.x && left.y == area.y && left.width == 512);
    assert(right.x == left.x + left.width && right.width == 513);
    assert(right.x + right.width == area.x + area.width);
    assert(same(fg_zone_rect(area, FG_ZONE_LEFT), left));
    assert(same(fg_zone_rect(area, FG_ZONE_MAXIMIZE), area));
    FgRect tl = fg_zone_rect(area, FG_ZONE_TOP_LEFT), br = fg_zone_rect(area, FG_ZONE_BOTTOM_RIGHT);
    assert(tl.x == area.x && tl.y == area.y && tl.width == 512 && tl.height == 360);
    assert(br.x + br.width == area.x + area.width && br.y + br.height == area.y + area.height);
    FgRect a = fg_zone_rect(area, FG_ZONE_LEFT_THIRD), b = fg_zone_rect(area, FG_ZONE_CENTER_THIRD),
           c = fg_zone_rect(area, FG_ZONE_RIGHT_THIRD);
    assert(a.x + a.width == b.x && b.x + b.width == c.x && c.x + c.width == area.x + area.width);
    FgRect two = fg_zone_rect(area, FG_ZONE_RIGHT_TWO_THIRDS);
    assert(two.x == b.x && two.x + two.width == area.x + area.width);
    for (int z = 0; z < FG_ZONE_COUNT; ++z) assert(fg_zone_from_nick(fg_zone_nicks[z]) == (FgZone)z);
    assert(fg_zone_from_nick("bogus") == FG_ZONE_NONE);
}

static void hotspots(void) {
    FgRect out = {-1025, 36, 1025, 720};
    FgSnapRules r = defaults();
    assert(fg_snap_zone(out, -1024, 37, &r) == FG_ZONE_TOP_LEFT);
    assert(fg_snap_zone(out, -1, 37, &r) == FG_ZONE_TOP_RIGHT);
    assert(fg_snap_zone(out, -1, 320, &r) == FG_ZONE_RIGHT);
    assert(fg_snap_zone(out, -1024, 320, &r) == FG_ZONE_LEFT);
    assert(fg_snap_zone(out, -500, 40, &r) == FG_ZONE_MAXIMIZE);
    assert(fg_snap_zone(out, -500, 700, &r) == FG_ZONE_NONE);
    assert(fg_snap_zone(out, -1024, 750, &r) == FG_ZONE_BOTTOM_LEFT);
    assert(fg_snap_zone(out, 0, 40, &r) == FG_ZONE_NONE);
    assert(fg_snap_zone(out, -1000, 300, &r) == FG_ZONE_NONE);
    /* A corner set to none falls back to its edge. */
    r.zone[FG_HOT_TOP_LEFT] = FG_ZONE_NONE;
    assert(fg_snap_zone(out, -1024, 37, &r) == FG_ZONE_LEFT);
    /* Reassigned corner. */
    r.zone[FG_HOT_TOP_LEFT] = FG_ZONE_LEFT_THIRD;
    assert(fg_snap_zone(out, -1024, 37, &r) == FG_ZONE_LEFT_THIRD);
    r.distance = 0;
    assert(fg_snap_zone(out, -1, 37, &r) == FG_ZONE_NONE);
}

static void seams(void) {
    FgRect outputs[] = {{0, 0, 1440, 900}, {1440, 0, 1280, 800}};
    assert(fg_shared_edges(outputs[0], outputs, 2) == FG_EDGE_RIGHT);
    assert(fg_shared_edges(outputs[1], outputs, 2) == FG_EDGE_LEFT);
    FgRect stacked[] = {{0, 0, 800, 600}, {0, 600, 800, 600}};
    assert(fg_shared_edges(stacked[0], stacked, 2) == FG_EDGE_BOTTOM);
    FgSnapRules r = defaults();
    r.shared = FG_EDGE_RIGHT;
    /* Crossing the seam slowly does not snap; pressing against it does. */
    assert(fg_snap_zone(outputs[0], 1430, 450, &r) == FG_ZONE_NONE);
    assert(fg_snap_zone(outputs[0], 1438, 450, &r) == FG_ZONE_RIGHT);
    assert(fg_snap_zone(outputs[0], 2, 450, &r) == FG_ZONE_LEFT);
}

static void workspaces(void) {
    FgWorkspaces w;
    fg_workspaces_init(&w, 4);
    int a, b;
    assert(w.count == 4 && w.current == 0);
    assert(fg_workspace_step(&w, 0, -1) == 0);
    assert(fg_workspace_step(&w, 0, 1) == 1);
    assert(fg_workspace_step(&w, 3, 1) == 3);
    assert(fg_workspace_step(&w, FG_WORKSPACE_ALL, 2) == 2);
    assert(fg_workspace_clamp(&w, 7) == 3);
    assert(fg_workspace_clamp(&w, FG_WORKSPACE_ALL) == FG_WORKSPACE_ALL);
    assert(fg_workspace_shows(&w, 0) && fg_workspace_shows(&w, FG_WORKSPACE_ALL) && !fg_workspace_shows(&w, 1));
    fg_workspace_remember(&w, 1, &a);
    fg_workspace_remember(&w, 2, &b);
    fg_workspace_remember(&w, FG_WORKSPACE_ALL, &b);
    assert(fg_workspace_recall(&w, 1) == &a && fg_workspace_recall(&w, 2) == &b);
    fg_workspace_forget(&w, &a);
    assert(!fg_workspace_recall(&w, 1) && fg_workspace_recall(&w, 2) == &b);
    fg_workspaces_init(&w, 40);
    assert(w.count == FG_WORKSPACES_MAX);
    fg_workspaces_init(&w, 0);
    assert(w.count == 1);
}

int main(void) {
    halves_and_zones();
    hotspots();
    seams();
    workspaces();
    return 0;
}
