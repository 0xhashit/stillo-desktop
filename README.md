<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo

Stillo is a lightweight Linux desktop written in C17: a native Xorg window manager, a native Wayland compositor (wlroots 0.20) and a GTK shell, with a Mission Control style Super overview, smooth optional motion, a dock, quick settings and plugins that survive upgrades.

![The Stillo desktop with Files and Terminal](docs/readme/desk.webp)

| Super overview | Window switcher |
| --- | --- |
| ![Overview](docs/readme/desk-overview.webp) | ![Alt+Tab switcher](docs/readme/desk-switcher.webp) |
| **Settings** | **Screenshots and markup** |
| ![Settings](docs/readme/st-settings.webp) | ![Screenshot tool](docs/readme/screenshot-tool.webp) |

## What is in this repository

- `src/core`, `src/x11`, `src/wayland`: window placement, the Xorg window manager and the Wayland compositor
- `src/shell`, `src/settings`, `src/plugins`: top bar, dock, overview, Settings and the plugin host ([plugin v1 contract](data/examples/PLUGINS.md))
- `src/lock`, `src/greeter`: the lock screen and the optional greetd login screen
- `src/screenshot`, `src/installer`, `src/calendar`, `src/displays`, `src/share-picker`: tools that ship in the desktop packages
- `data/`, `docs/`, `tests/`, `vm/` (the KVM test launcher) and `packaging/arch/`

The apps live in their own repositories: [stillo-files](https://github.com/0xhashit/stillo-files), [stillo-terminal](https://github.com/0xhashit/stillo-terminal), [stillo-monitor](https://github.com/0xhashit/stillo-monitor), [stillo-backup](https://github.com/0xhashit/stillo-backup), [stillo-agent](https://github.com/0xhashit/stillo-agent) and [stillo-drivers](https://github.com/0xhashit/stillo-drivers). The installation image is [stillo-linux](https://github.com/0xhashit/stillo-linux).

## Building

    meson setup build && meson compile -C build && meson test -C build

A checkout of this repository alone builds the desktop. When the app repositories are laid over it (`stillo-linux/tools/assemble-tree`), the same `meson.build` builds the whole family, and `packaging/arch/build-package` makes every pacman package (`stillo`, `stillo-terminal`, `stillo-files`, ...). See [packaging/arch/README.md](packaging/arch/README.md).

Start with [AGENTS.md](AGENTS.md) and [docs/REMAINING_WORK.md](docs/REMAINING_WORK.md) when working on the desktop.
