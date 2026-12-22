/* Hot corners and "show desktop", shared by both window managers (hot-corners.c). */
#ifndef STILLO_HOT_CORNERS_H
#define STILLO_HOT_CORNERS_H

#include "stillo.h"

typedef enum { FG_CORNER_NONE = -1, FG_CORNER_TOP_LEFT, FG_CORNER_TOP_RIGHT, FG_CORNER_BOTTOM_LEFT,
               FG_CORNER_BOTTOM_RIGHT, FG_CORNER_COUNT } FgCorner;

enum { FG_CORNER_REACH = 2,    /* pixels from the very corner that count as in it */
       FG_CORNER_LEAVE = 20,   /* how far the pointer goes before the corner works again */
       FG_ASIDE_MS = 320 };    /* windows sliding aside, or back */

/* The org.stillo.desktop keys, "hot-corner-top-left" and so on. A value is the name of a shortcut action
 * (fg_action_key) or "none". */
extern const char *const fg_corner_keys[FG_CORNER_COUNT];

/* A corner works where the pointer comes to a stop: not where another display continues beside it. */
bool fg_corner_active(FgRect output, FgCorner corner, const FgRect *outputs, int count);
FgCorner fg_corner_at(const FgRect *outputs, int count, double x, double y, int *output);
/* The pointer has gone far enough from a corner it was in for that corner to work again. */
bool fg_corner_left(FgRect output, FgCorner corner, double x, double y);
/* What a corner is set to do, or -1. Read from the settings each time, so a change applies at once. */
int fg_corner_action(FgCorner corner);
int fg_corner_delay(void); /* milliseconds the pointer rests there first */

/* Show desktop. How far a window moves to leave its display, to the nearer side that has no display beside it
 * (so it never crosses a neighbour); false when every side has one. */
bool fg_aside_offset(FgRect window, FgRect output, const FgRect *outputs, int count, int *dx, int *dy);
/* One press for the displays in scope: windows go aside while any display with windows still shows them all, and
 * come back otherwise. A display with something aside counts as cleared, whatever opened there since. */
bool fg_aside_hides(const int *shown, const int *aside, int count, int only);
/* How far along a slide is, 0 to 1, with its easing. */
double fg_aside_progress(int64_t elapsed_ms);

#endif
