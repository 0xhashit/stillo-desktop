#ifndef STILLO_SHELL_PROFILES_H
#define STILLO_SHELL_PROFILES_H

/* App profiles: one app, several isolated instances with their own user data. Profiles are kept in
 * $XDG_CONFIG_HOME/stillo/app-profiles.ini, one group per desktop id:
 *
 *   [com.anthropic.Claude.desktop]
 *   Profiles=Personal;Work
 *   Main=Personal          # uses the app's existing data; absent means the first profile, empty means none
 *   Isolation=auto         # auto, user-data-dir, xdg or home
 *
 * Every other profile keeps its data in $XDG_DATA_HOME/stillo/app-profiles/<app>/<profile>/. */

#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>
#include "tasks.h"

typedef void (*FgProfilesChanged)(void);

void fg_profiles_watch(FgProfilesChanged changed);
/* The app's profile names, or NULL when it has none. */
GStrv fg_profiles_for(GDesktopAppInfo *app);
/* The profile a window of this app belongs to: its launch profile, or the main profile for a window
 * started outside a profile. NULL when the app has no profiles or the window has no profile. */
char *fg_profiles_of_task(GDesktopAppInfo *app, FgTask *task);
/* Start the app, or one of its desktop actions when action is not NULL, in the given profile. */
gboolean fg_profiles_launch(GDesktopAppInfo *app, const char *action, const char *profile, GtkWidget *from);
/* Hand a URI (a sign-in callback link, say) to the app in the given profile. A running instance of that
 * profile receives it the way the app forwards a second launch to its first; otherwise the profile starts. */
gboolean fg_profiles_launch_uri(GDesktopAppInfo *app, const char *profile, const char *uri);
/* The profile that uses the app's existing data, or NULL. */
char *fg_profiles_main(GDesktopAppInfo *app);
/* Desktop ids of every app that has profiles. */
GStrv fg_profiles_apps(void);
/* stillo-shell --open-profile DESKTOP-ID PROFILE: start one profile and return an exit status. Session restore
 * uses it with the STILLO_APP_PROFILE value of a saved window, split at the first ':'. */
int fg_profiles_open_command(const char *desktop_id, const char *profile);
/* Opens the app on the Apps page of Stillo Settings, where its profiles are added, removed and configured. */
void fg_profiles_edit(GDesktopAppInfo *app, GtkWidget *from);

#endif
