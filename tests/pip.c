#include "stillo.h"
#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

int main(void) {
    FgRect area = {0, 36, 1920, 980};
    int w, h;
    /* A 16:9 player shrinks to a quarter of the width and keeps its shape. */
    fg_pip_size(area, 1280, 720, &w, &h);
    CHECK(w == 480 && h == 270);
    /* A tall window is limited by height instead. */
    fg_pip_size(area, 600, 2000, &w, &h);
    CHECK(h == area.height / 2 - FG_PIP_MARGIN && w < h);
    /* Small displays still give a usable minimum; large ones a maximum. */
    fg_pip_size((FgRect){0, 0, 800, 600}, 800, 450, &w, &h);
    CHECK(w == FG_PIP_MIN_WIDTH);
    fg_pip_size((FgRect){0, 0, 5120, 2880}, 1600, 900, &w, &h);
    CHECK(w == FG_PIP_MAX_WIDTH);

    FgRect r = fg_pip_anchor(area, 480, 270, FG_PIP_BOTTOM_RIGHT);
    CHECK(r.x == 1920 - 16 - 480 && r.y == 36 + 980 - 16 - 270);
    r = fg_pip_anchor(area, 480, 270, FG_PIP_TOP_LEFT);
    CHECK(r.x == 16 && r.y == 52);
    /* An oversized window is clipped to the area. */
    r = fg_pip_anchor((FgRect){100, 0, 400, 300}, 1000, 1000, FG_PIP_TOP_RIGHT);
    CHECK(r.x == 116 && r.width == 368 && r.height == 268);

    CHECK(fg_pip_nearest(area, (FgRect){1500, 800, 300, 150}) == FG_PIP_BOTTOM_RIGHT);
    CHECK(fg_pip_nearest(area, (FgRect){100, 900, 300, 150}) == FG_PIP_BOTTOM_LEFT);
    CHECK(fg_pip_nearest(area, (FgRect){1200, 50, 300, 150}) == FG_PIP_TOP_RIGHT);
    CHECK(fg_pip_nearest(area, (FgRect){20, 60, 300, 150}) == FG_PIP_TOP_LEFT);

    CHECK(fg_pip_title("Picture-in-Picture"));
    CHECK(fg_pip_title("Picture in picture"));
    CHECK(fg_pip_title("Bild-im-Bild"));
    CHECK(!fg_pip_title("Picture-in-Picture tutorial - YouTube"));
    CHECK(!fg_pip_title(NULL));
    if (!failures) printf("pip: all checks passed\n");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
