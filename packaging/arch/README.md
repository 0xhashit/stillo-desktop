# Arch and Manjaro package

`PKGBUILD` builds Stillo from this source tree with meson against the system `wlroots0.20` and installs the programs, both login sessions (Stillo on Wayland, and Stillo on Xorg as a fallback), data, schemas and example plugins. Tests and fixtures are not built or installed.

First time only, install the build tool and the runtime services the package depends on:

    sudo pacman -S --needed meson dunst xdg-desktop-portal-wlr polkit-gnome swaylock i3lock

Build, and rebuild after every change to the tree:

    packaging/arch/build-package

Each build gets a new version, `<meson version>.r<UTC date.time>`, so pacman treats it as an upgrade. The build uses 4 jobs (`STILLO_JOBS=2` for fewer) and works in `~/.cache/stillo-pkgbuild`. The packages land in `packaging/arch/out/`, which keeps the three newest builds, and the script prints the install command:

    sudo pacman -U packaging/arch/out/stillo-<version>-x86_64.pkg.tar.zst packaging/arch/out/stillo-terminal-<version>-x86_64.pkg.tar.zst

If `namcap` is installed, the script runs it on the PKGBUILD and the package. pacman's own hooks compile the GSettings schemas and refresh the desktop and icon caches.

## Build against the local Stillo GTK fork

Point `STILLO_GTK_PACKAGES` at the output directory from the fork's
`stillo/build-package`. Run from the assembled desktop tree.

```sh
export STILLO_GTK_PACKAGES=../stillo-repos/gtk3/stillo/out
packaging/arch/build-package
```

`gtk-pair` selects the newest GTK archive by package version and requires
the same version of Stillo GTK Layer Shell. Use trusted local builds only.
The recipe stages headers and libraries under makepkg's build directory.
It verifies that the shell uses `STILLO_GTK_1` before declaring the two
runtime dependencies on the desktop. Standalone applications continue to
work with stock GTK. The last line of the build output gives a command for
the [Stillo Linux VM](../../vm/README.md).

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

stillo-agent also brings what `flint doctor` asks of the host. `stillo-flint` runs `flint` in a delegated, capped
systemd user service inside `stillo-flint.slice` (5 GiB RAM, no swap, 2 CPUs, 768 tasks). `stillo-flint-setup` (or
**Set Up** under Settings > Agent > Agent's computer setup) creates a 12 GiB ext4 image at
`/var/lib/stillo/flint-storage.img`, mounted at `/srv/stillo/flint` by `srv-stillo-flint.mount` (this is the one step
that asks for the administrator password). It also installs Firecracker 1.17.0, checked against the checksum
published with its GitHub release, plus the pinned guest kernel, and writes FlintVM's host policy and
`~/.config/stillo/flint.env`. Internet and LAN access for the VM stays off until you turn it on in Settings or run
`stillo-flint-setup network on`. `stillo-flint-setup status` shows what is still missing.
