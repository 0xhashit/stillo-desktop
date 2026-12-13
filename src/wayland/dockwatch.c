/* Smart hide for the dock: after each frame, check whether a window on the current workspace overlaps
 * the dock's layer surface on that output, and tell the shell when that changes with the D-Bus signal
 * org.stillo.Shell.DockOverlap(s output, b covered, i reach). In its hiding modes the dock keeps its
 * surface at full size (with room above the bar for magnified icons) and only narrows its input region.
 * covered says a window overlaps that surface; reach says how close to the screen edge the nearest
 * overlapping window comes, in logical pixels (1000000 when none does), so the shell can
 * tell a window over the bar from one that only crosses the empty room above it. */
#include "internal.h"

#include <gio/gio.h>
#include <string.h>

/* The reach sent when no window overlaps the dock. */
#define DOCK_CLEAR 1000000

static void announce(const char *output, bool covered, int reach) {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus && g_dbus_connection_emit_signal(bus, NULL, "/org/stillo/Shell", "org.stillo.Shell", "DockOverlap",
                                             g_variant_new("(sbi)", output, covered, reach), NULL))
        g_dbus_connection_flush_sync(bus, NULL, NULL);
}

static bool dock_box(struct Monitor *m, struct wlr_box *out, uint32_t *anchor) {
    struct Panel *p;
    wl_list_for_each(p, &m->desktop->panels, link) {
        if (!p->mapped || p->surface->output != m->output || strcmp(p->surface->namespace, "stillo-dock") != 0)
            continue;
        int x, y;
        if (!wlr_scene_node_coords(&p->scene->tree->node, &x, &y)) continue;
        *out = (struct wlr_box){x, y, p->surface->surface->current.width, p->surface->surface->current.height};
        *anchor = p->surface->current.anchor;
        return !wlr_box_empty(out);
    }
    return false;
}

void fg_wl_dock_overlap_update(struct Monitor *m) {
    struct Desktop *d = m->desktop;
    struct wlr_box dock, overlap;
    uint32_t anchor = 0;
    bool covered = false;
    int reach = DOCK_CLEAR;
    /* The overview and the lock screen show no windows over the dock. */
    if (!d->locked && !d->overview && dock_box(m, &dock, &anchor)) {
        bool left = (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) && !(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        bool right = (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) && !(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        struct Window *w;
        wl_list_for_each(w, &d->views, link) {
            if (!w->mapped || w->minimized || !fg_wl_on_workspace(w)) continue;
            FgRect r = fg_wl_geometry(w);
            struct wlr_box box = {r.x, r.y, r.width, r.height};
            if (!wlr_box_intersection(&overlap, &box, &dock)) continue;
            covered = true;
            int gap = left ? overlap.x - dock.x
                    : right ? dock.x + dock.width - (overlap.x + overlap.width)
                    : dock.y + dock.height - (overlap.y + overlap.height);
            if (gap < reach) reach = gap;
        }
    }
    if (m->dock_known && m->dock_reach == reach) return;
    m->dock_known = true;
    m->dock_reach = reach;
    announce(m->output->name, covered, reach);
}
