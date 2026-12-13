/* The window switcher (Alt+Tab), shared by both display backends: its preferences, which windows or apps it
 * lists and in what order, the selection, the panel's layout and how it is painted. Each backend supplies the
 * windows (most recently used first), shows the panel and moves its live previews; see src/wayland/switcher.c
 * and src/x11/switcher.c. Preferences live in org.stillo.desktop.switcher and are edited in Settings >
 * Multitasking. */
#ifndef STILLO_SWITCHER_H
#define STILLO_SWITCHER_H

#include "stillo.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { FG_SWITCH_GROUP_WINDOWS, FG_SWITCH_GROUP_APPS } FgSwitchGroup;
typedef enum { FG_SWITCH_STYLE_PREVIEWS, FG_SWITCH_STYLE_ICONS } FgSwitchStyle;
typedef enum { FG_SWITCH_ORDER_RECENT, FG_SWITCH_ORDER_OPENED, FG_SWITCH_ORDER_NAME } FgSwitchOrder;
typedef enum { FG_SWITCH_SIZE_SMALL, FG_SWITCH_SIZE_MEDIUM, FG_SWITCH_SIZE_LARGE } FgSwitchSize;

typedef struct {
    FgSwitchGroup group;
    bool profiles_apart;   /* with apps grouped, each app profile counts as an app of its own */
    bool all_workspaces;   /* list windows from every workspace, not only the current one */
    bool current_monitor;  /* list only windows on the display the switcher opens on */
    FgSwitchStyle style;
    FgSwitchSize size;
    FgSwitchOrder order;
    bool minimized;        /* list minimized windows (after the others when ordered by use) */
    int delay;             /* milliseconds the keys must be held before the panel shows; a quick tap just switches */
} FgSwitchPrefs;

void fg_switch_prefs_defaults(FgSwitchPrefs *);
/* Reads org.stillo.desktop.switcher; a missing schema or key keeps the default. */
void fg_switch_prefs_load(FgSwitchPrefs *);

/* One window as the backend sees it. Strings are copied by fg_switch_build. */
typedef struct {
    void *handle;          /* the backend's window */
    const char *app_id;    /* Wayland app id or X11 class: finds the icon and the app's name */
    const char *profile;   /* STILLO_APP_PROFILE, "<desktop id>:<profile>", or NULL */
    const char *title;
    unsigned workspace;    /* or FG_WORKSPACE_ALL */
    int monitor;           /* the display that holds the window's centre */
    bool minimized, focused;
    uint64_t opened;       /* smaller means opened earlier */
    FgRect rect;           /* its frame, for the preview's shape */
} FgSwitchWindow;

typedef struct {
    size_t *members;       /* indices into windows, most recently used first */
    size_t count;
    char *key;             /* the app (and profile) these windows share */
} FgSwitchEntry;

typedef struct {
    FgSwitchPrefs prefs;
    FgSwitchWindow *windows; /* copies, most recently used first */
    size_t window_count;
    FgSwitchEntry *entries;
    size_t entry_count;
    size_t selected;
    /* Alt+` (or Down on an app): the entries are the windows of one app. -1 when not. */
    long expanded;
    bool single_app;       /* opened with Alt+`: only ever the focused app's windows */
    unsigned workspace;    /* the current workspace when it opened */
    int monitor;           /* the display it opened on */
} FgSwitchList;

/* What to list: every window the backend could switch to, most recently used first. single_app lists
 * only the windows of the focused window's app (Alt+`). Returns false when there is nothing to switch to. */
bool fg_switch_build(FgSwitchList *, const FgSwitchPrefs *, const FgSwitchWindow *windows, size_t count,
                     unsigned workspace, int monitor, bool single_app);
void fg_switch_free(FgSwitchList *);
/* The first selection: the entry after the focused one (or before it, going backwards). */
void fg_switch_select_initial(FgSwitchList *, bool backwards);
void fg_switch_step(FgSwitchList *, int delta);
/* Shows the windows of the selected app as entries (Down, or `), or goes back to the apps (Up). */
bool fg_switch_expand(FgSwitchList *);
bool fg_switch_collapse(FgSwitchList *);
/* The window that choosing the selection focuses: the app's most recent window in apps mode. */
void *fg_switch_chosen(const FgSwitchList *);
/* A window closed while the switcher is open. Returns false when nothing is left to switch to. */
bool fg_switch_forget(FgSwitchList *, void *handle);
/* The window an entry shows: the most recently used of its members. */
const FgSwitchWindow *fg_switch_face(const FgSwitchList *, size_t entry);
/* "<app id>" or "<app id>#<profile>", lower case: how windows are grouped into apps. */
char *fg_switch_app_key(const char *app_id, const char *profile, bool profiles_apart);
/* The profile's own name from a STILLO_APP_PROFILE tag, or NULL. */
const char *fg_switch_profile_name(const char *profile);

/* ---- Layout, in logical pixels relative to the panel's top-left corner ---- */

typedef struct {
    FgRect card;    /* the whole cell: the selection box surrounds it */
    FgRect preview; /* where the window preview or the app icon goes */
    FgRect caption; /* the icon and title line under a preview */
} FgSwitchCell;

typedef struct {
    int width, height;
    FgSwitchCell *cells;
    size_t count;
    FgRect title;   /* icons style: the selected item's name under the icons */
    int radius;     /* the panel's corner radius */
} FgSwitchLayout;

/* Lays the entries out to fit in max_width x max_height (the work area of the display, with a margin). */
void fg_switch_layout(FgSwitchLayout *, const FgSwitchList *, int max_width, int max_height);
void fg_switch_layout_free(FgSwitchLayout *);
/* The entry under a point in panel coordinates, or -1. */
long fg_switch_hit(const FgSwitchLayout *, double x, double y);
/* The selection box around a cell. */
FgRect fg_switch_highlight_box(const FgSwitchLayout *, size_t entry);

/* ---- Painting (switcher-paint.c), with cairo in logical pixels; scale is the output's ---- */

typedef struct _cairo cairo_t;
typedef struct _cairo_surface cairo_surface_t;
typedef enum { FG_SWITCH_DARK, FG_SWITCH_LIGHT, FG_SWITCH_CONTRAST_DARK, FG_SWITCH_CONTRAST_LIGHT } FgSwitchLook;

/* The color scheme and high-contrast setting, read now. */
FgSwitchLook fg_switch_look(void);
/* The frosted panel: frost is a blurred image of what lies behind it (any size, it is stretched), or NULL. */
void fg_switch_paint_panel(cairo_t *, const FgSwitchLayout *, FgSwitchLook, cairo_surface_t *frost);
/* The panel's soft shadow, for a canvas margin pixels larger than the panel on every side. */
int fg_switch_shadow_margin(void);
void fg_switch_paint_shadow(cairo_t *, const FgSwitchLayout *, FgSwitchLook);
/* The selection box at r. */
void fg_switch_paint_highlight(cairo_t *, FgRect r, FgSwitchLook);
/* Captions, icons, counts and the frames previews sit in. preview draws one window preview into its box,
 * already clipped to rounded corners (the Xorg backend); NULL leaves the boxes for the caller's own nodes. */
typedef void (*FgSwitchPreviewFn)(cairo_t *, const FgSwitchWindow *, FgRect box, void *data);
void fg_switch_paint_content(cairo_t *, const FgSwitchList *, const FgSwitchLayout *, FgSwitchLook, double scale,
                             FgSwitchPreviewFn preview, void *data);
/* Shrinks an image of the area behind the panel and blurs it into a frosted backdrop. Takes the image. */
cairo_surface_t *fg_switch_frost(cairo_surface_t *behind);
/* The preview corner radius, for backends that round previews themselves. */
int fg_switch_preview_radius(void);
/* The app's display name ("Firefox"), with a profile's name after it ("Firefox · Work"). Caller frees. */
char *fg_switch_app_label(const FgSwitchWindow *);

#endif
