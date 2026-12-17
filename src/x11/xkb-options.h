#pragma once

/* Applies org.gnome.desktop.input-sources xkb-options to the X server, now and when they change. */
void fg_x11_xkb_options_watch(void);

/* An input device was plugged in: give it the same options. */
void fg_x11_xkb_options_keyboard_added(void);
