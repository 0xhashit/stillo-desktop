#ifndef STILLO_OVERVIEW_MOTION_H
#define STILLO_OVERVIEW_MOTION_H
#include <gtk/gtk.h>

GtkWidget *fg_overview_motion_new(GtkWidget *window, GtkWidget *face, gboolean side);
void fg_overview_motion_set_open(GtkWidget *motion, gboolean open);
gboolean fg_overview_motion_is_closing(GtkWidget *motion);
#endif
