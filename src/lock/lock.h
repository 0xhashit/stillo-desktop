/* stillo-lock: Stillo's screen locker. main.c runs a small supervisor that keeps the session covered and
 * restarts the locker UI if it crashes; the UI process draws through wayland.c (ext-session-lock-v1) or
 * x11.c (override-redirect windows with keyboard and pointer grabs). ui.c draws the same picture for both,
 * info.c gathers what it shows from D-Bus, and auth.c checks the password with PAM in a helper process. */
#ifndef STILLO_LOCK_H
#define STILLO_LOCK_H

#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <stdbool.h>
#include <xkbcommon/xkbcommon.h>

/* Exit statuses of the UI process. Anything else, a crash included, makes the supervisor restart it. */
enum { FG_LOCK_UNLOCKED = 0, FG_LOCK_CANNOT = 3 };

/* ---- auth.c ---- */
/* Fork the PAM helper. Call before any thread starts. */
bool fg_auth_spawn(void);
/* Check a password; done runs on the main loop with PAM's last message, if any (such as an account locked
 * after too many attempts). The caller wipes its own copy. */
void fg_auth_check(const char *password, size_t length, void (*done)(bool ok, const char *message, gpointer data),
                   gpointer data);

/* ---- ui.c ---- */
enum { FG_HIT_FIELD = 1, FG_HIT_SUBMIT, FG_HIT_PREVIOUS, FG_HIT_PLAY, FG_HIT_NEXT };
typedef struct {
    double x, y, w, h;
    int action;
} FgHit;

/* One output's picture. Sizes are logical pixels; the buffer is width * scale by height * scale. */
typedef struct {
    int width, height;
    double scale;
    char *name;    /* connector, such as DP-1, or NULL */
    bool primary;  /* shows the password field, media and notifications */
    FgHit hits[8];
    int hit_count;
    cairo_surface_t *backdrop; /* the blurred wallpaper at buffer size */
    int backdrop_w, backdrop_h;
} FgView;

void fg_ui_init(void);
/* Mark one view primary: the preferred display when it is present, else the first. */
void fg_ui_choose_primary(FgView **views, int count);
/* Paint the view into a buffer of width * scale by height * scale device pixels. */
void fg_ui_draw(FgView *view, cairo_t *cr);
void fg_ui_view_clear(FgView *view);
void fg_ui_key(xkb_keysym_t sym, uint32_t codepoint, bool ctrl);
void fg_ui_set_caps_lock(bool on);
/* The active keyboard layout's short name, shown beside the field when there is more than one; NULL hides it. */
void fg_ui_set_layout(struct xkb_keymap *keymap, xkb_layout_index_t group); /* NULL keymap: none */
/* The pointer moved onto this view: it becomes the one with the password field. Returns whether it changed. */
bool fg_ui_activate(FgView *view, FgView **views, int count);
/* A cairo image of a picture, without GDK's display (the locker has none). */
cairo_surface_t *fg_ui_surface_from_pixbuf(const GdkPixbuf *pixbuf);
void fg_ui_click(FgView *view, double x, double y);
/* Animation and clock ticks ask the backend to repaint through this hook. */
extern void (*fg_ui_redraw)(void);
/* Called once the password is accepted. The backend unlocks and quits its loop. */
extern void (*fg_ui_unlock)(void);

/* ---- info.c ---- */
typedef struct {
    char *app, *summary, *body;
    char *icon, *entry; /* the Notify call's app_icon and desktop-entry hint, either may be empty */
    gint64 time; /* wall clock, microseconds */
} FgNote;
typedef struct {
    char *title, *artist, *player;
    bool playing, can_previous, can_next;
    cairo_surface_t *art; /* square, or NULL */
} FgMedia;
enum { FG_NET_NONE, FG_NET_WIRED, FG_NET_WIFI, FG_NET_OTHER };

void fg_info_init(void (*changed)(void));
const FgMedia *fg_info_media(void); /* NULL when nothing is playing or paused */
void fg_info_media_action(const char *method);
GPtrArray *fg_info_notes(void); /* of FgNote, oldest first */
int fg_info_battery(bool *charging); /* percent, or -1 without a battery */
int fg_info_network(int *strength);  /* FG_NET_*, strength 0..100 for Wi-Fi */

/* ---- backends ---- */
int fg_wayland_run(void);
int fg_x11_run(void);

#endif
