#ifndef STILLO_APPEARANCE_H
#define STILLO_APPEARANCE_H

#include "palette.h"
#include <glib.h>

#ifndef STILLO_UBUNTU_THEME
#define STILLO_UBUNTU_THEME 0
#endif
#ifndef STILLO_DATA_DIR
#define STILLO_DATA_DIR "/usr/share/stillo"
#endif

/* The edition's own theme, for the installer. The desktop follows the color theme chosen in Settings (palette.h). */
static inline const char *fg_theme_name(gboolean light) {
    if (STILLO_UBUNTU_THEME) return light ? "Stillo-Ubuntu-Light" : "Stillo-Ubuntu-Dark";
    return light ? "Stillo-Light" : "Stillo-Dark";
}

static inline const char *fg_icon_theme(gboolean light) {
    if (STILLO_UBUNTU_THEME) return light ? "Yaru" : "Yaru-dark";
    return light ? "Papirus-Light" : "Papirus-Dark";
}

/* Ubuntu updates these stable aliases with the artwork for each LTS release. */
static inline const char *fg_default_wallpaper(gboolean dark) {
    if (STILLO_UBUNTU_THEME) {
        const char *path = dark ? "/usr/share/backgrounds/ubuntu-wallpaper-d.png"
                                : "/usr/share/backgrounds/warty-final-ubuntu.png";
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) return path;
    }
    return dark ? STILLO_DATA_DIR "/wallpaper-dark.jpg" : STILLO_DATA_DIR "/wallpaper-light.jpg";
}

#endif
