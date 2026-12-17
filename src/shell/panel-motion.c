#include "panel-motion.h"
#include "../motion/animation.h"

/* Quick Settings and the notification center trade margins inside a fixed holder.
 * A flat Xorg panel has no shadow or space for a slide. */
static void place_face(FgPanelMotion *panel) {
    int travel = panel->shadow ? 14 : 0;
    int offset = (int)((1.0 - panel->visible) * travel + 0.5);
    gtk_widget_set_margin_top(panel->face, travel - offset);
    gtk_widget_set_margin_bottom(panel->face, panel->shadow + offset);
    gtk_widget_set_opacity(panel->face, panel->shadow ? panel->visible : 1.0);
}

void fg_panel_motion_init(FgPanelMotion *panel, GtkWidget *face, int shadow) {
    *panel = (FgPanelMotion){.face = face, .shadow = shadow};
    place_face(panel);
}

static gboolean move(GtkWidget *window, double t, gpointer data) {
    FgPanelMotion *panel = data;
    panel->visible = panel->from + ((panel->closing ? 0.0 : 1.0) - panel->from) * t;
    place_face(panel);
    if (t < 1) return G_SOURCE_CONTINUE;
    panel->tick = 0;
    if (panel->closing) gtk_widget_destroy(window);
    return G_SOURCE_REMOVE;
}

void fg_panel_motion_set_open(FgPanelMotion *panel, GtkWidget *window, gboolean open) {
    panel->closing = !open;
    panel->from = panel->visible;
    guint ms = panel->shadow ? (open ? 240 * (1 - panel->from) : 160 * panel->from) : 0;
    fg_animate(window, &panel->tick, ms, open ? FG_OUT_CUBIC : FG_IN_CUBIC, FALSE, move, panel);
}
