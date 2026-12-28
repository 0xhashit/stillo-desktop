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

/* Destroys a popup window that a press may have just closed, once no mouse button is held any more. */
void fg_destroy_after_release(GtkWidget *window);
/* The popup opened again before that. */
void fg_destroy_cancel(GtkWidget *window);
