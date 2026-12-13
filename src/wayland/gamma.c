/* Gamma tables for Night Light: the shell sends warmer ramps over wlr-gamma-control. Since wlroots 0.19
 * the scene applies them while it builds each frame, as a color transform of the output. A display that
 * cannot take the table refuses it, and the client is told it failed, so the shell can say Night Light
 * is unavailable there. */
#include "internal.h"
#include <wlr/types/wlr_gamma_control_v1.h>

void fg_wl_gamma_init(struct Desktop *d) {
    struct wlr_gamma_control_manager_v1 *manager = wlr_gamma_control_manager_v1_create(d->display);
    if (manager) wlr_scene_set_gamma_control_manager_v1(d->scene, manager);
}
