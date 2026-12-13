#ifndef STILLO_DISPLAY_H
#define STILLO_DISPLAY_H
#include <glib.h>
typedef struct {
    char *name;
    int width, height;
    double refresh;
    gboolean preferred;
} DisplayMode;
typedef struct {
    /* name is the connector. identity is the monitor's EDID make/model/serial, or
     * NULL for anonymous panels. key is unique within one state: identity, with
     * the connector appended when two connected panels report the same identity. */
    char *name, *description, *identity, *key;
    GPtrArray *modes;
    int current, x, y, rotation;
    double scale;
    gboolean enabled, primary;
} DisplayHead;
typedef struct {
    gboolean wayland;
    GPtrArray *heads;
    /* X11 outputs that were unplugged while a CRTC still drives them. */
    GPtrArray *stale;
} DisplayState;
typedef struct {
    int width, height;
} DisplaySize;

DisplayState *display_read(gboolean wayland, GError **error);
/* Fixture construction, used by the tests. */
DisplayState *display_state_new(gboolean wayland);
DisplayHead *display_add_head(DisplayState *state, const char *connector, const char *identity);
void display_add_mode(DisplayHead *head, int width, int height, double refresh, gboolean current,
                      gboolean preferred);
void display_assign_keys(DisplayState *state);
void display_free(DisplayState *state);
DisplayHead *display_find(DisplayState *state, const char *connector);
char **display_command(DisplayState *state, DisplayHead *only);
gboolean display_run(char **argv, gboolean dry, GError **error);
gboolean display_save(DisplayState *state, GError **error);
int display_restore(gboolean wayland);
gboolean display_restore_state(DisplayState *state, gboolean *found, GError **error);

/* Sizes every connected head can show at scale 1 and normal rotation, largest first. */
GArray *display_common_sizes(DisplayState *state);
gboolean display_is_mirrored(DisplayState *state);
/* The common size to mirror at: the largest within every panel's native mode. */
gboolean display_mirror_size(DisplayState *state, int *width, int *height);
gboolean display_mirror(DisplayState *state, int width, int height);
/* Lays enabled heads out left to right in their current order. */
void display_extend(DisplayState *state);
int display_mode_for(DisplayHead *head, int width, int height, double refresh);
void display_head_size(DisplayHead *head, int *width, int *height);

/* Rewrites a saved command so that it names only connectors present in now and
 * leaves at least one output enabled. */
char **display_revalidate(char **command, DisplayState *now);
/* A sorted, newline-joined list of connected connector names. */
char *display_connected(DisplayState *state);
char *display_preferred_connector(void);
void display_set_preferred_connector(const char *connector);
/* The Xorg session's single interface scale; 0 when the installed schema lacks it. */
double display_interface_scale(void);
void display_set_interface_scale(double scale);
char *display_guard_path(void);
gboolean display_guard_active(void);
char *display_profile_path(DisplayState *state);
void display_identity_from_edid(const guint8 *edid, gsize length, char **identity,
                                char **description);
/* Kernel DRM hotplug notifications: a non-blocking netlink socket, or -1. The X
 * server only notices some connector changes when asked to re-detect them. */
int display_hotplug_open(void);
gboolean display_hotplug_drain(int fd);
void display_probe_x11(void);
#endif
