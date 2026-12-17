/* Shortcuts that apps may use while another app has the focus (the GlobalShortcuts portal), as the person
 * allowed them. Shared by xdg-desktop-portal-stillo, which asks and watches, and Settings > Keyboard, which
 * lists them. One group per app and shortcut in ~/.config/stillo/app-shortcuts.ini:
 *
 *   [discord/discord-push-to-talk]
 *   app=discord            the app's ID, or its program name when the portal was not given one
 *   app-name=Discord
 *   description=Push to talk
 *   trigger=CTRL+w         the XDG shortcut the app asked for
 *   allowed=true
 */
#ifndef STILLO_APP_SHORTCUTS_H
#define STILLO_APP_SHORTCUTS_H
#include <glib.h>

#define FG_SHORTCUT_SHIFT 1u
#define FG_SHORTCUT_CTRL 4u
#define FG_SHORTCUT_ALT 8u
#define FG_SHORTCUT_SUPER 64u

char *fg_app_shortcuts_path(void);
GKeyFile *fg_app_shortcuts_load(void);
gboolean fg_app_shortcuts_save(GKeyFile *file);
/* "CTRL+SHIFT+w" (XDG shortcuts) or "<Control><Shift>w" (GTK): the unshifted keysym, lower case, and modifiers. */
gboolean fg_shortcut_parse(const char *trigger, guint32 *keysym, guint32 *mods);
/* "Ctrl+Shift+W" for people to read, or NULL when the trigger cannot be read. */
char *fg_shortcut_label(const char *trigger);
#endif
