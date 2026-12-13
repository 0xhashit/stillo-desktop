#pragma once
#include <cairo.h>
#include <glib.h>

typedef struct Thumbs Thumbs;
/* img is NULL when the capture failed; it is only valid during the call. */
typedef void (*ThumbDone)(cairo_surface_t *img, gpointer data);

/* NULL without a Wayland display. */
Thumbs *thumbs_new(void);
void thumbs_free(Thumbs *);
gboolean thumbs_toplevel_info(Thumbs *, const char *identifier, const char **app_id, const char **title);
gboolean thumbs_output_info(Thumbs *, const char *name, const char **model, const char **description, int *width,
                            int *height);
gboolean thumbs_capture_toplevel(Thumbs *, const char *identifier, int max_w, int max_h, ThumbDone, gpointer);
gboolean thumbs_capture_output(Thumbs *, const char *name, int max_w, int max_h, ThumbDone, gpointer);
