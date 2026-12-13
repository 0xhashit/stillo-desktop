#ifndef STILLO_DISPLAY_EDITOR_H
#define STILLO_DISPLAY_EDITOR_H
#include <gtk/gtk.h>

/* Exit statuses of `stillo-displays --guard`, which the editor runs around every change. */
enum { GUARD_KEPT = 0, GUARD_FAILED = 1, GUARD_REVERTED = 2, GUARD_HOTPLUG = 3 };

gboolean display_wayland_session(void);
/* The display arrangement editor: map, mirroring and the selected display's settings, with
 * Identify, Reload and Apply. Embedded in Stillo Settings' Displays page. */
GtkWidget *display_editor_new(void);
#endif
