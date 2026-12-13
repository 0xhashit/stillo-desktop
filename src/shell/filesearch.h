#ifndef STILLO_FILESEARCH_H
#define STILLO_FILESEARCH_H

#include <gio/gio.h>

/* Consumes folders. All IO runs in a bounded, cancellable worker. */
void fg_file_search(const char *text, char **folders, GCancellable *cancel, GAsyncReadyCallback ready);

#endif
