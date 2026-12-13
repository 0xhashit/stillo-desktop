#include "stillo.h"
#include <string.h>

const char *const fg_zone_nicks[FG_ZONE_COUNT] = {
    "none", "left-half", "right-half", "maximize", "top-half", "bottom-half",
    "top-left", "top-right", "bottom-left", "bottom-right",
    "left-third", "center-third", "right-third", "left-two-thirds", "right-two-thirds"};
const char *const fg_hotspot_keys[FG_HOT_COUNT] = {
    "snap-edge-left", "snap-edge-right", "snap-edge-top", "snap-edge-bottom",
    "snap-corner-top-left", "snap-corner-top-right", "snap-corner-bottom-left", "snap-corner-bottom-right"};

FgRect fg_snap_half(FgRect area, int right) {
    int left_width = area.width / 2;
    if (right) {
        area.x += left_width;
        area.width -= left_width;
    } else {
        area.width = left_width;
    }
    return area;
}

static FgRect span(FgRect area, int first, int last, int parts, bool horizontal) {
    int size = horizontal ? area.width : area.height;
    int start = size * first / parts, end = size * last / parts;
    if (horizontal) {
        area.x += start;
        area.width = end - start;
    } else {
        area.y += start;
        area.height = end - start;
    }
    return area;
}

FgRect fg_zone_rect(FgRect a, FgZone zone) {
    switch (zone) {
    case FG_ZONE_LEFT: return fg_snap_half(a, 0);
    case FG_ZONE_RIGHT: return fg_snap_half(a, 1);
    case FG_ZONE_TOP: return span(a, 0, 1, 2, false);
    case FG_ZONE_BOTTOM: return span(a, 1, 2, 2, false);
    case FG_ZONE_TOP_LEFT: return span(fg_snap_half(a, 0), 0, 1, 2, false);
    case FG_ZONE_TOP_RIGHT: return span(fg_snap_half(a, 1), 0, 1, 2, false);
    case FG_ZONE_BOTTOM_LEFT: return span(fg_snap_half(a, 0), 1, 2, 2, false);
    case FG_ZONE_BOTTOM_RIGHT: return span(fg_snap_half(a, 1), 1, 2, 2, false);
    case FG_ZONE_LEFT_THIRD: return span(a, 0, 1, 3, true);
    case FG_ZONE_CENTER_THIRD: return span(a, 1, 2, 3, true);
    case FG_ZONE_RIGHT_THIRD: return span(a, 2, 3, 3, true);
    case FG_ZONE_LEFT_TWO_THIRDS: return span(a, 0, 2, 3, true);
    case FG_ZONE_RIGHT_TWO_THIRDS: return span(a, 1, 3, 3, true);
    case FG_ZONE_MAXIMIZE: case FG_ZONE_NONE: case FG_ZONE_COUNT: break;
    }
    return a;
}

FgZone fg_zone_from_nick(const char *nick) {
    for (int i = 0; nick && i < FG_ZONE_COUNT; ++i)
        if (strcmp(nick, fg_zone_nicks[i]) == 0) return (FgZone)i;
    return FG_ZONE_NONE;
}

static int band(const FgSnapRules *r, unsigned edge) {
    int seam = r->seam < r->distance ? r->seam : r->distance;
    return (r->shared & edge) ? seam : r->distance;
}

FgZone fg_snap_zone(FgRect out, double x, double y, const FgSnapRules *r) {
    double dx = x - out.x, dy = y - out.y;
    if (!r || r->distance < 1 || dx < 0 || dx >= out.width || dy < 0 || dy >= out.height)
        return FG_ZONE_NONE;
    bool left = dx < band(r, FG_EDGE_LEFT), right = dx >= out.width - band(r, FG_EDGE_RIGHT);
    bool top = dy < band(r, FG_EDGE_TOP), bottom = dy >= out.height - band(r, FG_EDGE_BOTTOM);
    /* A corner extends along both edges so that it is easy to hit with a fast drag. */
    int reach = r->distance * 3 > 48 ? r->distance * 3 : 48;
    int reach_x = reach < out.width / 4 ? reach : out.width / 4;
    int reach_y = reach < out.height / 4 ? reach : out.height / 4;
    bool near_top = dy < reach_y, near_bottom = dy >= out.height - reach_y;
    bool near_left = dx < reach_x, near_right = dx >= out.width - reach_x;
    FgHotspot order[3];
    int n = 0;
    if ((left && near_top) || (top && near_left)) order[n++] = FG_HOT_TOP_LEFT;
    else if ((right && near_top) || (top && near_right)) order[n++] = FG_HOT_TOP_RIGHT;
    else if ((left && near_bottom) || (bottom && near_left)) order[n++] = FG_HOT_BOTTOM_LEFT;
    else if ((right && near_bottom) || (bottom && near_right)) order[n++] = FG_HOT_BOTTOM_RIGHT;
    if (left) order[n++] = FG_HOT_LEFT;
    else if (right) order[n++] = FG_HOT_RIGHT;
    if (top) order[n++] = FG_HOT_TOP;
    else if (bottom) order[n++] = FG_HOT_BOTTOM;
    for (int i = 0; i < n; ++i)
        if (r->zone[order[i]] != FG_ZONE_NONE) return r->zone[order[i]];
    return FG_ZONE_NONE;
}

unsigned fg_shared_edges(FgRect o, const FgRect *outputs, int count) {
    unsigned shared = 0;
    for (int i = 0; i < count; ++i) {
        FgRect p = outputs[i];
        if (p.x == o.x && p.y == o.y && p.width == o.width && p.height == o.height) continue;
        bool rows = p.y < o.y + o.height && p.y + p.height > o.y;
        bool cols = p.x < o.x + o.width && p.x + p.width > o.x;
        if (rows && p.x + p.width == o.x) shared |= FG_EDGE_LEFT;
        if (rows && p.x == o.x + o.width) shared |= FG_EDGE_RIGHT;
        if (cols && p.y + p.height == o.y) shared |= FG_EDGE_TOP;
        if (cols && p.y == o.y + o.height) shared |= FG_EDGE_BOTTOM;
    }
    return shared;
}

void fg_workspaces_init(FgWorkspaces *w, unsigned count) {
    memset(w, 0, sizeof(*w));
    w->count = count < 1 ? 1 : count > FG_WORKSPACES_MAX ? FG_WORKSPACES_MAX : count;
}

unsigned fg_workspace_clamp(const FgWorkspaces *w, unsigned ws) {
    if (ws == FG_WORKSPACE_ALL) return ws;
    return ws < w->count ? ws : w->count - 1;
}

unsigned fg_workspace_step(const FgWorkspaces *w, unsigned from, int delta) {
    long target = (long)fg_workspace_clamp(w, from == FG_WORKSPACE_ALL ? w->current : from) + delta;
    if (target < 0) target = 0;
    if (target >= (long)w->count) target = w->count - 1;
    return (unsigned)target;
}

bool fg_workspace_shows(const FgWorkspaces *w, unsigned ws) {
    return ws == FG_WORKSPACE_ALL || ws == w->current;
}

void fg_workspace_remember(FgWorkspaces *w, unsigned ws, void *window) {
    if (ws < FG_WORKSPACES_MAX) w->focus[ws] = window;
}

void *fg_workspace_recall(const FgWorkspaces *w, unsigned ws) {
    return ws < FG_WORKSPACES_MAX ? w->focus[ws] : NULL;
}

void fg_workspace_forget(FgWorkspaces *w, void *window) {
    for (int i = 0; i < FG_WORKSPACES_MAX; ++i)
        if (w->focus[i] == window) w->focus[i] = NULL;
}

FgRect fg_rect_carry(FgRect r, FgRect from, FgRect to) {
    r.width = r.width < to.width ? r.width : to.width;
    r.height = r.height < to.height ? r.height : to.height;
    double fx = from.width > r.width ? (double)(r.x - from.x) / (from.width - r.width) : .5;
    double fy = from.height > r.height ? (double)(r.y - from.y) / (from.height - r.height) : .5;
    fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
    fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
    r.x = to.x + (int)(fx * (to.width - r.width));
    r.y = to.y + (int)(fy * (to.height - r.height));
    return r;
}
