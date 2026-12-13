/* App profile window styles: an optional, subtle coloured border around the windows of an app profile.
 * The colour comes from app-profiles.ini (see src/shell/profiles.h), in the app's group:
 *
 *   BorderColors=Work=#ff9f0a;Client A=#30d158
 *
 * Both window managers look a window's profile tag (STILLO_APP_PROFILE, "<desktop id>:<profile>") up here. */
#ifndef STILLO_PROFILE_STYLE_H
#define STILLO_PROFILE_STYLE_H

#include <stdbool.h>
#include <stdint.h>

enum { FG_PROFILE_BORDER_WIDTH = 2 };

/* The border colour (0xRRGGBB) for windows with this profile tag. False when the profile has none. */
bool fg_profile_border(const char *tag, uint32_t *rgb);
/* Forget the cached file so the next lookup reads it again. */
void fg_profile_styles_reload(void);
/* The directory and file name to watch for changes. Free the directory with g_free. */
char *fg_profile_styles_dir(void);
const char *fg_profile_styles_file(void);

#endif
