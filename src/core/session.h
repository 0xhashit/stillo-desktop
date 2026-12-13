#ifndef STILLO_SESSION_H
#define STILLO_SESSION_H
/* Saved sessions: both backends describe their windows here, and the session file brings the same apps back
 * on the same workspace, monitor and place after a logout or restart.
 *
 * Files, shared with the shell:
 *   $XDG_STATE_HOME/stillo/session.ini   the latest snapshot, rewritten whenever the windows change
 *   $XDG_STATE_HOME/stillo/restore-next  restore once at the next login ("Restart and restore")
 *   $XDG_RUNTIME_DIR/stillo-session-frozen
 *       while present the snapshot is not rewritten, so apps closing during logout or shutdown are not
 *       recorded as closed. The shell creates it before ending the session; the core removes it on start.
 * org.stillo.desktop restore-session restores at every login. */
#include "stillo.h"
#include <stdbool.h>
#include <sys/types.h>

typedef enum { FG_PLACE_FLOATING, FG_PLACE_ZONE, FG_PLACE_MAXIMIZED, FG_PLACE_FULLSCREEN } FgPlacement;

typedef struct {
    char *app;      /* Wayland app_id or X11 WM_CLASS class */
    char *desktop;  /* desktop file id used to relaunch, when one matches */
    char **argv;    /* the process command line, used when no desktop file matches */
    char *cwd;
    char *profile;  /* STILLO_APP_PROFILE of the process, if any */
    int group;      /* windows of one process share a group and are launched once */
    unsigned workspace;
    FgRect output;  /* the monitor the window was on */
    FgRect box;     /* floating geometry, in layout coordinates */
    FgPlacement placement;
    FgZone zone;
    bool minimized, claimed;
} FgSavedWindow;

typedef struct {
    FgSavedWindow *windows;
    int count, capacity, groups;
    long long loaded_at; /* monotonic microseconds; restored windows are matched for a limited time */
} FgSession;

/* Describing the running session. pid may be 0 when the client's process is unknown. */
FgSession *fg_session_new(void);
void fg_session_add(FgSession *, const char *app, pid_t pid, unsigned workspace, FgRect output, FgRect box,
                    FgPlacement placement, FgZone zone, bool minimized);
/* Writes the snapshot when it differs from the last write and the session is not frozen. */
void fg_session_save(FgSession *);
/* Waits for a snapshot that is still being written; call it before the session exits. */
void fg_session_flush(void);
void fg_session_free(FgSession *);

/* Restoring. fg_session_restore_start clears a stale freeze, and when restore is wanted (once or always)
 * loads the snapshot and launches its apps. It returns NULL when there is nothing to restore. */
FgSession *fg_session_restore_start(void);
/* Finds the saved state for a newly mapped window, or NULL. Each entry is handed out once. */
const FgSavedWindow *fg_session_claim(FgSession *, const char *app, pid_t pid);
/* Places a saved box on the current monitors: the same monitor when it still exists, else the nearest one. */
FgRect fg_session_fit(const FgSavedWindow *, const FgRect *outputs, int count, FgRect *output);
FgPlacement fg_placement_from_nick(const char *);
#endif
