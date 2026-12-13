#ifndef STILLO_SHELL_TASKS_H
#define STILLO_SHELL_TASKS_H

#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>

/* One application window, as published by the X11 window manager (EWMH) or by the
 * Wayland compositor (wlr-foreign-toplevel-management). */
typedef struct {
    char *app_id;     /* Wayland app_id, or X11 _GTK_APPLICATION_ID / WM_CLASS class */
    char *instance;   /* X11 WM_CLASS instance, NULL on Wayland */
    char *title;
    char *profile_app; /* desktop id of the app profile the window was started in, or NULL */
    char *profile;     /* that profile's name */
    gboolean minimized, active, ready;
    guint64 focus_order; /* larger is more recently focused */
    GdkMonitor *monitor;
    gpointer handle;     /* backend object */
} FgTask;

typedef void (*FgTasksChanged)(gpointer data);

void fg_tasks_init(void);
/* Every ready task, oldest first. Do not keep the pointers beyond the current main-loop turn. */
GPtrArray *fg_tasks_list(void);
void fg_tasks_watch(FgTasksChanged changed, gpointer data);
void fg_tasks_unwatch(FgTasksChanged changed, gpointer data);
void fg_task_activate(FgTask *task);
void fg_task_minimize(FgTask *task);
void fg_task_close(FgTask *task);
/* Tell the window manager where this window's dock icon is, for minimize motion. */
void fg_task_set_icon_geometry(FgTask *task, GtkWidget *icon);
/* The installed app a window belongs to, matched as the dock does, or NULL. Owned by the cache: do not unref. */
GDesktopAppInfo *fg_task_app(FgTask *task);

#endif
