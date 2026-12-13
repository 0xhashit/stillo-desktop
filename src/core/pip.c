/* Picture in picture: placement shared by the Xorg window manager and the Wayland compositor.
 * A pinned window shrinks to a small size that keeps its shape, sits in a corner of the work area, and
 * snaps back to the nearest corner whenever it is moved or resized. */
#include "stillo.h"
#include <glib.h>
#include <string.h>

void fg_pip_size(FgRect area, int width, int height, int *out_width, int *out_height) {
    if (width < 1) width = 16;
    if (height < 1) height = 9;
    int w = CLAMP(area.width / 4, FG_PIP_MIN_WIDTH, FG_PIP_MAX_WIDTH);
    int h = (int)((long)w * height / width);
    int tallest = MAX(area.height / 2 - FG_PIP_MARGIN, 120);
    if (h > tallest) {
        h = tallest;
        w = (int)((long)h * width / height);
    }
    *out_width = MAX(w, 1);
    *out_height = MAX(h, 1);
}

FgRect fg_pip_anchor(FgRect area, int width, int height, FgPipCorner corner) {
    width = MIN(width, area.width - 2 * FG_PIP_MARGIN);
    height = MIN(height, area.height - 2 * FG_PIP_MARGIN);
    FgRect r = {area.x + FG_PIP_MARGIN, area.y + FG_PIP_MARGIN, MAX(width, 1), MAX(height, 1)};
    if (corner == FG_PIP_TOP_RIGHT || corner == FG_PIP_BOTTOM_RIGHT)
        r.x = area.x + area.width - FG_PIP_MARGIN - r.width;
    if (corner == FG_PIP_BOTTOM_LEFT || corner == FG_PIP_BOTTOM_RIGHT)
        r.y = area.y + area.height - FG_PIP_MARGIN - r.height;
    return r;
}

FgPipCorner fg_pip_nearest(FgRect area, FgRect box) {
    bool right = 2 * (box.x - area.x) + box.width > area.width;
    bool bottom = 2 * (box.y - area.y) + box.height > area.height;
    return bottom ? (right ? FG_PIP_BOTTOM_RIGHT : FG_PIP_BOTTOM_LEFT) : (right ? FG_PIP_TOP_RIGHT : FG_PIP_TOP_LEFT);
}

/* Browsers open their own picture-in-picture players as ordinary windows with a well-known title. */
bool fg_pip_title(const char *title) {
    static const char *const known[] = {
        "picture-in-picture", "picture in picture", "bild-im-bild", "bild im bild",
    };
    if (!title || !*title) return false;
    g_autofree char *lower = g_utf8_strdown(title, -1);
    for (unsigned i = 0; i < G_N_ELEMENTS(known); ++i)
        if (strcmp(lower, known[i]) == 0) return true;
    return false;
}
