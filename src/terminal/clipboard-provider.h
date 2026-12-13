#ifndef STILLO_CLIPBOARD_PROVIDER_H
#define STILLO_CLIPBOARD_PROVIDER_H

#include <gtk/gtk.h>

/* Returns newly allocated argv. The optional display name is a static string. */
char **fg_history_resolve(const char *provider, const char *const *custom, const char **name);
char **fg_history_from_settings(GSettings *settings, const char **name);
void fg_history_launch(GtkWindow *parent, GSettings *settings);

#endif
