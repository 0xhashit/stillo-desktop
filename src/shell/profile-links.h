#ifndef STILLO_SHELL_PROFILE_LINKS_H
#define STILLO_SHELL_PROFILE_LINKS_H

/* Links for app profiles. An app such as Claude signs in through the browser, which then opens a link in the
 * app's own scheme (claude://...). The system would hand that link to the app started without a profile, so a
 * second profile waiting for its sign-in never sees it.
 *
 * While an app has a profile besides its main one, the shell makes itself the handler of every
 * x-scheme-handler/<scheme> the app's desktop file lists. It writes $XDG_DATA_HOME/applications/stillo-open-
 * <scheme>.desktop, which runs "stillo-shell --open-uri <desktop id> %u", and makes that the default in
 * $XDG_CONFIG_HOME/mimeapps.list. The handler it replaced is kept in the file as X-Stillo-Previous-Handler
 * and goes back when the app's extra profiles are removed. When the app makes itself the default again,
 * the shell takes the handler back.
 *
 * The link goes to the profile whose window was active last ($XDG_RUNTIME_DIR/stillo/app-profile-focus.ini,
 * kept by the shell): that is the window the sign-in started from. A profile that is no longer running gives
 * way to one that is, and with nothing known the main profile gets it. The profile's own launch command,
 * with the same data directory, then reaches its running instance. */

void fg_profile_links_init(void);
/* stillo-shell --open-uri DESKTOP-ID URI. Returns an exit status. */
int fg_profile_links_open_command(const char *desktop_id, const char *uri);

#endif
