#pragma once
#include <gio/gdesktopappinfo.h>

/* An installed app the user can launch from this desktop entry id, or NULL. */
GDesktopAppInfo *fg_installed_app(const char *id);
/* A pinned entry resolves to itself, or to an installed app that fills the same role
   (Nautilus for Thunar, Firefox for Epiphany). The dock and Settings share this. */
GDesktopAppInfo *fg_resolve_pinned(const char *id);
/* App groups: a pinned entry "divider:N" starts a new group (shown only with org.stillo.dock groups). */
gboolean fg_pinned_is_divider(const char *id);
/* A divider entry that is not in ids yet. Free with g_free. */
char *fg_pinned_new_divider(char **ids);
