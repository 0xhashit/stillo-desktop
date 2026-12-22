#ifndef STILLO_CORE_H
#define STILLO_CORE_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int x, y, width, height;
} FgRect;

/* Snap zones: where a window goes. Hotspots: where the pointer is released. */
typedef enum {
    FG_ZONE_NONE, FG_ZONE_LEFT, FG_ZONE_RIGHT, FG_ZONE_MAXIMIZE, FG_ZONE_TOP, FG_ZONE_BOTTOM,
    FG_ZONE_TOP_LEFT, FG_ZONE_TOP_RIGHT, FG_ZONE_BOTTOM_LEFT, FG_ZONE_BOTTOM_RIGHT,
    FG_ZONE_LEFT_THIRD, FG_ZONE_CENTER_THIRD, FG_ZONE_RIGHT_THIRD,
    FG_ZONE_LEFT_TWO_THIRDS, FG_ZONE_RIGHT_TWO_THIRDS, FG_ZONE_COUNT
} FgZone;
typedef enum {
    FG_HOT_LEFT, FG_HOT_RIGHT, FG_HOT_TOP, FG_HOT_BOTTOM,
    FG_HOT_TOP_LEFT, FG_HOT_TOP_RIGHT, FG_HOT_BOTTOM_LEFT, FG_HOT_BOTTOM_RIGHT, FG_HOT_COUNT
} FgHotspot;
enum { FG_EDGE_LEFT = 1, FG_EDGE_RIGHT = 2, FG_EDGE_TOP = 4, FG_EDGE_BOTTOM = 8 };
typedef struct {
    FgZone zone[FG_HOT_COUNT];
    int distance;   /* band width at an outer display edge */
    int seam;       /* narrower band where two displays meet */
    unsigned shared; /* FG_EDGE_* bits of edges that touch another display */
} FgSnapRules;

extern const char *const fg_zone_nicks[FG_ZONE_COUNT];
extern const char *const fg_hotspot_keys[FG_HOT_COUNT];
FgRect fg_snap_half(FgRect area, int right);
/* r moved from one work area to another: same relative place, shrunk to fit. */
FgRect fg_rect_carry(FgRect r, FgRect from, FgRect to);
FgRect fg_zone_rect(FgRect area, FgZone zone);
FgZone fg_zone_from_nick(const char *nick);
FgZone fg_snap_zone(FgRect output, double x, double y, const FgSnapRules *rules);
/* Reads the snapping preferences. shared names the output's edges that touch another output. */
void fg_snap_rules_load(FgSnapRules *rules, unsigned shared);
FgZone fg_drag_zone(FgRect output, unsigned shared, double x, double y);
unsigned fg_shared_edges(FgRect output, const FgRect *outputs, int count);

/* Workspaces shared by both display backends. Windows carry a workspace index or FG_WORKSPACE_ALL. */
#define FG_WORKSPACES_MAX 9
#define FG_WORKSPACE_ALL 0xFFFFFFFFu
typedef struct {
    unsigned count, current;
    void *focus[FG_WORKSPACES_MAX];
} FgWorkspaces;
void fg_workspaces_init(FgWorkspaces *, unsigned count);
unsigned fg_workspace_step(const FgWorkspaces *, unsigned from, int delta);
unsigned fg_workspace_clamp(const FgWorkspaces *, unsigned workspace);
bool fg_workspace_shows(const FgWorkspaces *, unsigned workspace);
void fg_workspace_remember(FgWorkspaces *, unsigned workspace, void *window);
void *fg_workspace_recall(const FgWorkspaces *, unsigned workspace);
void fg_workspace_forget(FgWorkspaces *, void *window);
unsigned fg_workspace_count_setting(void);
bool fg_workspace_count_store(unsigned count);

/* Rebindable shortcuts. Accelerators use the GTK text form, for example "<Super><Shift>Page_Down". */
typedef enum {
    FG_ACT_OVERVIEW, FG_ACT_TERMINAL, FG_ACT_LOCK, FG_ACT_AGENT_TRANSLATE,
    FG_ACT_SCREENSHOT_UI, FG_ACT_SCREENSHOT_SCREEN, FG_ACT_SCREENSHOT_WINDOW, FG_ACT_SCREENSHOT_AREA, FG_ACT_SCREEN_RECORD,
    FG_ACT_SWITCH_WINDOWS, FG_ACT_SWITCH_GROUP, FG_ACT_CLOSE, FG_ACT_MINIMIZE,
    FG_ACT_SNAP_LEFT, FG_ACT_SNAP_RIGHT, FG_ACT_MAXIMIZE, FG_ACT_RESTORE, FG_ACT_PIP,
    FG_ACT_SHOW_DESKTOP, FG_ACT_SHOW_DESKTOP_DISPLAY,
    FG_ACT_TILE_TOP_LEFT, FG_ACT_TILE_TOP_RIGHT, FG_ACT_TILE_BOTTOM_LEFT, FG_ACT_TILE_BOTTOM_RIGHT,
    FG_ACT_TILE_LEFT_THIRD, FG_ACT_TILE_CENTER_THIRD, FG_ACT_TILE_RIGHT_THIRD,
    FG_ACT_TILE_LEFT_TWO_THIRDS, FG_ACT_TILE_RIGHT_TWO_THIRDS,
    FG_ACT_WORKSPACE_PREV, FG_ACT_WORKSPACE_NEXT, FG_ACT_MOVE_PREV, FG_ACT_MOVE_NEXT,
    FG_ACT_WORKSPACE_1,
    FG_ACT_MOVE_1 = FG_ACT_WORKSPACE_1 + FG_WORKSPACES_MAX,
    FG_ACT_COUNT = FG_ACT_MOVE_1 + FG_WORKSPACES_MAX,
    FG_ACT_RESERVED = -2
} FgAction;
enum { FG_MOD_SHIFT = 1, FG_MOD_CTRL = 4, FG_MOD_ALT = 8, FG_MOD_SUPER = 64,
       FG_MOD_MASK = FG_MOD_SHIFT | FG_MOD_CTRL | FG_MOD_ALT | FG_MOD_SUPER };
typedef struct {
    uint32_t sym, mods;
} FgAccel;
#define FG_BINDINGS_PER_ACTION 4
#define FG_PLUGIN_SHORTCUTS_MAX 32
/* Plugin shortcuts come after the built-in actions: a lookup result of FG_ACT_COUNT + i is plugin_key[i],
 * written "<plugin-id>/<action>" by the shell from the plugins' manifests. */
typedef struct {
    FgAccel accel[FG_ACT_COUNT][FG_BINDINGS_PER_ACTION];
    unsigned count[FG_ACT_COUNT];
    FgAccel plugin_accel[FG_PLUGIN_SHORTCUTS_MAX];
    char plugin_key[FG_PLUGIN_SHORTCUTS_MAX][192];
    unsigned plugin_count;
} FgBindings;
const char *fg_action_key(FgAction);
const char *fg_action_title(FgAction);
bool fg_accel_parse(const char *text, FgAccel *out);
bool fg_accel_reserved(FgAccel);
void fg_bindings_clear(FgBindings *);
bool fg_bindings_add(FgBindings *, FgAction, FgAccel);
int fg_bindings_lookup(const FgBindings *, uint32_t sym, uint32_t mods);
int fg_bindings_conflict(const FgBindings *, FgAccel, int ignore);
void fg_bindings_load(FgBindings *);
uint32_t fg_keysym_normalize(uint32_t sym);

/* Picture in picture (pip.c): a small window above the others, on every workspace, kept in a corner. */
enum { FG_PIP_MARGIN = 16, FG_PIP_MIN_WIDTH = 240, FG_PIP_MAX_WIDTH = 560 };
typedef enum { FG_PIP_TOP_LEFT, FG_PIP_TOP_RIGHT, FG_PIP_BOTTOM_LEFT, FG_PIP_BOTTOM_RIGHT } FgPipCorner;
void fg_pip_size(FgRect area, int width, int height, int *out_width, int *out_height);
FgRect fg_pip_anchor(FgRect area, int width, int height, FgPipCorner corner);
FgPipCorner fg_pip_nearest(FgRect area, FgRect box);
bool fg_pip_title(const char *title);

/* The window menu (window-menu.c): right click on a title bar, or Alt+Space in GTK apps. stillo-window-menu
 * shows it at a layout position and prints the chosen action; the returned descriptor reads that line. */
typedef enum { FG_MENU_NONE, FG_MENU_PIP, FG_MENU_MINIMIZE, FG_MENU_MAXIMIZE, FG_MENU_CLOSE } FgMenuAction;
enum { FG_MENU_IS_PIP = 1, FG_MENU_IS_MAXIMIZED = 2 };
int fg_window_menu_open(int x, int y, unsigned flags);
FgMenuAction fg_window_menu_read(int fd);
void fg_window_menu_close(void);

/* Move settings and data left by Fagran, the former name, to their Stillo places (src/core/migrate.c). */
void fg_migrate_from_fagran(void);
char *fg_migrate_text(const char *text);
/* Copy Chromium-family login databases and check the keyring before apps start (src/core/browser-guard.c). */
void fg_guard_browser_logins(void);
int fg_back_up_browser_logins(const char *config_dir, const char *state_dir);
/* Chromium and Electron through Xwayland on machines with two GPUs (src/core/gpu-quirk.c). */
int fg_gpu_count(const char *sysfs_root);
bool fg_virtio_2d_only(const char *sysfs_root);
int fg_apply_chromium_gpu_quirk(const char *config_dir, const char *state_dir, const char *sysfs_root);
void fg_start_shell(void);
void fg_restart_shell(void); /* a fresh stillo-shell, as after a GPU reset */
void fg_toggle_overview(void);
void fg_run_plugin_shortcut(const FgBindings *, int lookup);
void fg_launch_terminal(void);
void fg_lock_session(void);
/* Starts stillo-screenshot with one of --ui, --screen, --window or --record. */
void fg_launch_screenshot(const char *mode);
/* A double tap of Shift: shows or hides the agent overlay when stillo-agent is installed and the shortcut is on. */
void fg_toggle_agent(void);
void fg_agent_translate(void); /* Translate shortcut: stillo-agent --translate */
bool fg_motion_enabled(void);
int fg_x11_run(void);
int fg_wayland_run(void);

#endif
