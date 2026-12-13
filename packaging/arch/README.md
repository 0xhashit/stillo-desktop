# Arch and Manjaro package

`PKGBUILD` builds Stillo from this source tree with meson against the system `wlroots0.20` and installs the programs, both login sessions (Stillo and Stillo on Xorg), data, schemas and example plugins. Tests and fixtures are not built or installed.

First time only, install the build tool and the runtime services the package depends on:

    sudo pacman -S --needed meson dunst xdg-desktop-portal-wlr polkit-gnome swaylock i3lock

Build, and rebuild after every change to the tree:

    packaging/arch/build-package

Each build gets a new version, `<meson version>.r<UTC date.time>`, so pacman treats it as an upgrade. The build uses 4 jobs (`STILLO_JOBS=2` for fewer) and works in `~/.cache/stillo-pkgbuild`. The packages land in `packaging/arch/out/`, which keeps the three newest builds, and the script prints the install command:

    sudo pacman -U packaging/arch/out/stillo-<version>-x86_64.pkg.tar.zst packaging/arch/out/stillo-terminal-<version>-x86_64.pkg.tar.zst

If `namcap` is installed, the script runs it on the PKGBUILD and the package. pacman's own hooks compile the GSettings schemas and refresh the desktop and icon caches.

## Upgrading from Fagran

Stillo was called Fagran. The `stillo` package replaces, provides and conflicts with `fagran`, so `pacman -U` offers to remove `fagran` while it installs `stillo`. Then choose **Stillo** (or **Stillo on Xorg**) on the login screen, because the old session entries are gone. At the first Stillo login, `stillo-core` moves `~/.config/fagran`, `~/.local/share/fagran` and `~/.local/state/fagran` to their `stillo` names and copies the desktop's dconf settings (`user-db:fagran`) into `user-db:stillo`, renaming the shipped apps, plugins and themes. The old dconf database is left as it was. Plugins written for Fagran keep working unchanged: see "Plugins written for Fagran" in `data/examples/PLUGINS.md`.

## The terminal (stillo-terminal)

Stillo Terminal is its own package, `stillo-terminal-<version>.pkg.tar.zst`. `stillo` depends on it, so install both
in one `pacman -U` (the first upgrade moves `/usr/bin/stillo-terminal` from `stillo` to `stillo-terminal`, which pacman
allows only within one transaction). The terminal needs only GTK 3 and VTE, so it also runs without the desktop; its
options are in Settings > Terminal when `stillo` is installed.

## The login screen (stillo-greeter)

The same build also makes `stillo-greeter-<version>.pkg.tar.zst`, Stillo's own login screen for greetd. It is
optional and changes nothing until you run `sudo stillo-greeter-setup enable`; `sudo stillo-greeter-setup disable`
goes back to the previous display manager (also from a text console). See `docs/GREETER.md`.

## The agent overlay (stillo-agent)

The same build also makes `stillo-agent-<version>.pkg.tar.zst`, an optional AI agent overlay. Once it is installed,
a quick double tap of Shift opens it with the cursor in the message box, and Settings gets an **Agent** page that lists
what still needs setting up (a model provider, the agent's own FlintVM computer, voice input). Without the package,
double Shift does nothing and Settings shows no Agent page. Install it in the same `pacman -U` as `stillo`:

    sudo pacman -U packaging/arch/out/stillo-<version>-x86_64.pkg.tar.zst packaging/arch/out/stillo-terminal-<version>-x86_64.pkg.tar.zst packaging/arch/out/stillo-agent-<version>-x86_64.pkg.tar.zst

Its optional dependencies add Claude Code as a provider (`claude-code`), screenshots as context (`grim` on Wayland,
`imagemagick` on Xorg), desktop control on Xorg (`xdotool`; Wayland needs nothing extra) and voice input (`python`,
`libpulse`, `curl`). The agent's own computer needs FlintVM (`flint`), which is not packaged here.
