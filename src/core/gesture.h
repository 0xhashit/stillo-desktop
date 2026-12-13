#ifndef STILLO_GESTURE_H
#define STILLO_GESTURE_H
/* Touchpad swipes shared by both display backends: which gesture a swipe is, how far along it is, how
 * fast the fingers move, where it should settle when they lift, and the spring that carries it there. */
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    FG_SWIPE_UNDECIDED, /* the fingers have not moved far enough to tell the direction */
    FG_SWIPE_IGNORED,   /* a direction that no gesture uses with this many fingers */
    FG_SWIPE_OVERVIEW,  /* vertical: up opens the overview, down closes it */
    FG_SWIPE_WORKSPACE, /* horizontal: left goes to the next workspace, right to the previous one */
} FgSwipeKind;

typedef struct {
    int overview, workspace; /* fingers for each gesture: 3 or 4, 0 when the gesture is off */
} FgGestureFingers;

typedef struct {
    FgSwipeKind kind;
    unsigned fingers;
    FgGestureFingers want;
    double sx, sy;     /* travel before the direction is decided */
    double progress;   /* along the decided axis, in whole steps: 1 = a full workspace or a fully open overview */
    double velocity;   /* steps per second, smoothed */
    int64_t last_us;   /* time of the last update */
} FgSwipe;

/* Finger travel, in libinput's pointer units, for one full step. */
#define FG_SWIPE_WORKSPACE_DISTANCE 420.0
#define FG_SWIPE_OVERVIEW_DISTANCE 300.0
#define FG_SWIPE_DECIDE_DISTANCE 14.0

/* Whether the desktop takes a swipe with this many fingers rather than passing it to the app. */
bool fg_swipe_claims(FgGestureFingers want, unsigned fingers);
void fg_swipe_begin(FgSwipe *, FgGestureFingers want, unsigned fingers, int64_t now_us);
/* Adds a finger movement. Returns true on the update that decides the kind. Progress grows when the
 * fingers move left (workspaces) or up (overview), as the content follows the fingers. */
bool fg_swipe_update(FgSwipe *, double dx, double dy, int64_t now_us);
/* Where a released swipe settles, as a whole step between lo and hi: the progress the momentum would
 * carry it to, rounded, with a quick flick enough to move one step. */
int fg_swipe_target(const FgSwipe *, int lo, int hi);
/* Stretch past an end: the content moves less and less the further the fingers pull. */
double fg_swipe_resist(double progress, double lo, double hi);

/* A critically damped spring: it starts with the finger's velocity and settles without overshoot. */
typedef struct {
    double from, velocity, target;
    int64_t start_us;
} FgGlide;
void fg_glide_start(FgGlide *, double from, double velocity, double target, int64_t now_us);
/* The position at now_us; sets *done once it has settled on the target. */
double fg_glide_at(const FgGlide *, int64_t now_us, bool *done);

/* The fingers chosen in Settings > Trackpad & Mouse. */
FgGestureFingers fg_gesture_fingers_setting(void);
#endif
