# Packaging Stillo

This page describes what a distribution package of Stillo installs, what it needs at run time, and how a release is checked. Package names in the tables are Debian and Ubuntu names. The [Arch Linux and Manjaro](#arch-linux-and-manjaro) section lists the Arch names.

The Wayland compositor needs wlroots 0.20. wlroots 0.20 installs versioned names: `wlroots-0.20.pc` and headers under `include/wlroots-0.20`. Ubuntu 24.04, the lab guest, has no wlroots 0.20 package, so the guest builds it from source into `/opt/wlroots-0.20` (see `vm/guest/wlroots`).

## Supported package backends

`data/platform/stillo-platform` resolves os-release ID and ID_LIKE against the native tools and package
database. Missing or ambiguous systems cannot start privileged transactions. Meson selects native hooks
automatically. Package builders set `-Dsystem_backend=apt` or `-Dsystem_backend=pacman` explicitly.
The [Debian packaging guide](../packaging/debian/README.md) covers the Ubuntu and Debian build matrix.
Build from a complete assembled tree, including the optional app sources.

## What `meson install` installs

- Programs: `stillo-core`, `stillo-shell`, `stillo-settings`, `stillo-displays`, `stillo-terminal`, `stillo-tray-bridge`, `stillo-choose` and `stillo-resource-monitor`, the optional resource monitor plugin.
- Sessions: `wayland-sessions/stillo-wayland.desktop` and `xsessions/stillo-x11.desktop`. A display manager lists them as "Stillo" (Wayland, the default) and "Stillo on Xorg" (the fallback).
- Data under `share/stillo`: the theme, the dconf profile and defaults, the GSettings schemas, the wallpapers, the example plugins (Calculator, Clipboard History, Focus Timer, Media Controls, Emoji & Symbols, Bookmarks & SSH, Weather, World Clock and Keep Awake, all off until enabled) and the plugin helper libraries `stillo.py` and `stillo.js` in `share/stillo/plugin-sdk`.

Test programs and the plugin compatibility fixtures are not built by `meson compile` or installed. `meson test` builds them when it needs them, so a release build can run the tests without shipping their binaries.

## Runtime dependencies

These are needed by the installed programs:

| Need | Packages |
|---|---|
| Compositor and window manager | `libwlroots-0.20` (Debian; built from source on Ubuntu 24.04), `libwayland-server0`, `libxkbcommon0`, `libxcb*` (randr, icccm, keysyms, composite, shape), `libcairo2`, `xwayland` |
| Shell, settings and terminal | `libgtk-3-0t64`, `libgtk-layer-shell0`, `libvte-2.91-0`, `libnm0`, `libayatana-appindicator3-1`, `libdbusmenu-gtk3-4` |
| Display settings | `wlr-randr` on Wayland, `x11-xserver-utils` (xrandr) on Xorg |
| Session services | `dbus-user-session`, `dconf-gsettings-backend`, `gsettings-desktop-schemas`, `dunst`, `xdg-desktop-portal-gtk`, `xdg-desktop-portal-wlr`, a polkit agent (`policykit-1-gnome`) |
| Locking | `swaylock` on Wayland, `i3lock` on Xorg |
| Fonts and icons | `fonts-dejavu-core`, `papirus-icon-theme` |

These are optional and only change what is offered:

- `gjs`: needed only by plugins written in JavaScript, such as World Clock.
- `python3-gi`: needed only by plugins written in Python, such as Keep Awake.
- `wl-clipboard` (Wayland) and `xclip` (Xorg): let plugins put text on the clipboard (Calculator, Emoji & Symbols, Clipboard History). Clipboard History reads the Wayland clipboard with `wl-paste`, through the compositor's data-control protocol.
- `gir1.2-soup-3.0` (`libsoup3`): currency conversion in Calculator. GTK 3 for Python (`gir1.2-gtk-3.0`): Clipboard History's Super+V picker and its Xorg clipboard reader.
- File search is opt-in and needs nothing extra.
- The C resource monitor (`stillo-resource-monitor`) can be split into its own package.
- Stillo Terminal (`stillo-terminal`, its desktop file, the `org.stillo.terminal` schema and `share/stillo-terminal`) is its own package on Arch, and only it needs VTE (0.78 or newer). The desktop depends on it.

The everyday apps in the lab image (Thunar, Mousepad, Galculator, Ristretto, Atril and others) are recommendations. They are not dependencies. A Stillo package must not pull in GNOME Shell, Plasma or a desktop-session metapackage.

## Build dependencies

`meson`, `ninja-build`, `pkg-config`, a C17 compiler, `libwlroots-0.20-dev`, `wayland-protocols` (1.47 or newer, for the protocol enum headers that wlroots 0.20 includes) and the `-dev` packages for every library above. `meson test` also needs Python 3, the D-Bus tools and PyGObject.

## Arch Linux and Manjaro

Manjaro and Arch ship wlroots 0.20 as `wlroots0.20`. No source build is needed.

| Need | Packages |
|---|---|
| Compositor and window manager | `wlroots0.20`, `wayland`, `libxkbcommon`, `xcb-util-keysyms`, `xcb-util-wm`, `cairo`, `pango`, `pixman`, `xorg-xwayland` |
| Shell, settings and terminal | `gtk3`, `gtk-layer-shell`, `vte3`, `libnm`, `libayatana-appindicator`, `libdbusmenu-gtk3` |
| Display settings | `wlr-randr` on Wayland, `xorg-xrandr` on Xorg |
| Session services | `dbus`, `dconf`, `gsettings-desktop-schemas`, `dunst`, `xdg-desktop-portal-gtk`, `xdg-desktop-portal-wlr`, `polkit-gnome` |
| Locking | `swaylock` on Wayland, `i3lock` on Xorg |
| Build | `meson`, `ninja`, `pkgconf`, `gcc`, `wayland-protocols` |

wlroots 0.20 is built with assertions on Arch. A listener left on a wlroots object when it is destroyed aborts the compositor, so remove every listener before the object goes away, including at shutdown.

## Release checks

1. `meson test -C build` passes.
2. `vm/check-budget` reports the session within its budgets on both backends. It measures whole-session PSS, idle CPU, wakeups and overview latency, with the session idle and no test apps open.
3. `vm/check-motion` and `vm/check-lock` pass on both backends.
4. A clean install and an upgrade over the previous release both work from an ordinary user session. Both sessions appear in a display manager and start. Installed v1 plugins keep working after the upgrade.
5. The runtime closure is checked with `apt-get install --simulate` on a minimal image: the dependencies must not pull in another desktop.
