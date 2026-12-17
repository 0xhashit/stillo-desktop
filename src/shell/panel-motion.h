#pragma once

#include <gtk/gtk.h>

typedef struct {
    GtkWidget *face;
    int shadow;
    gboolean closing;
    double visible, from;
    guint tick;
} FgPanelMotion;

void fg_panel_motion_init(FgPanelMotion *panel, GtkWidget *face, int shadow);
void fg_panel_motion_set_open(FgPanelMotion *panel, GtkWidget *window, gboolean open);
