#pragma once
#include "zones.h"
#include <cairo.h>
#include <gtk/gtk.h>

/* Natural Earth 1:50m land and country borders, packed in world.map.
 * Cities passed in are the ones drawn; Russian zones are never among them. */
void map_draw(cairo_t *cr, int width, int height, const Zone **cities, guint count, const Zone *selected, gboolean light);
const Zone *map_pick(int width, int height, double x, double y, const Zone **cities, guint count);
