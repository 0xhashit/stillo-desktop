<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo

Stillo is a lightweight Linux desktop written in C17: a native Wayland compositor (wlroots 0.20) and a GTK shell, with a native Xorg session as a fallback. It has a Mission Control style Super overview, workspaces, an Alt+Tab switcher, a dock, a top bar with Quick Settings and a notification center, smooth optional motion, trackpad gestures, picture in picture, dynamic wallpapers, color themes, hot corners, desktop widgets on a grid, notifications with settings per app, and plugins that keep working across upgrades.

![The Stillo desktop with Files and Terminal](docs/readme/desk.webp)

| Super overview | Window switcher |
| --- | --- |
| ![Overview](docs/readme/desk-overview.webp) | ![Alt+Tab switcher](docs/readme/desk-switcher.webp) |
| **Settings and color themes** | **Screenshots and markup** |
| ![Settings](docs/readme/st-settings.webp) | ![Screenshot tool](docs/readme/screenshot-tool.webp) |
| **Notes** | **Desktop widgets** |
| ![Notes](docs/readme/st-notes.webp) | ![Widgets on the grid](docs/readme/desk-widgets.webp) |

## Install

Download [Stillo Linux](https://github.com/stillo-org/stillo-linux/releases/latest), the installation image with everything set up, or add the desktop to Arch Linux or Manjaro from Stillo's signed pacman repository ([four steps on stillo.org](https://stillo.org/packages.html)):

    sudo pacman -Syu stillo-keyring stillo-desktop

On Ubuntu 24.04 LTS, Ubuntu 26.04 LTS or Debian 13 (64-bit PCs), add Stillo's signed APT repository ([steps for each release](https://stillo.org/download.html#apt)):

    sudo apt update && sudo apt install stillo-desktop

Stillo uses the system's own package manager for updates, drivers and restore points. To build the packages yourself, see the [Debian and Ubuntu guide](packaging/debian/README.md).

`stillo-desktop` installs the desktop with every app. For less, install `stillo` (the desktop and its terminal) and pick from the packages below, then choose **Stillo** on the login screen. **Stillo on Xorg** is a fallback for computers where the Wayland session has problems; it gets bug fixes only.

| Package | What it is | Source |
| --- | --- | --- |
| `stillo` | Window manager, compositor, shell, Settings, lock screen, screenshot tool, installer | this repository |
| `stillo-greeter` | Optional login screen for greetd ([docs/GREETER.md](docs/GREETER.md)) | this repository |
| `stillo-notes` | Notes and to-do lists in Markdown, with dictation, call transcripts and Notion sync | [stillo-notes](https://github.com/stillo-org/stillo-notes) |
| `stillo-calendar` | Google and Microsoft 365 calendars in the top bar ([docs/CALENDAR.md](docs/CALENDAR.md)) | this repository |
| `stillo-updates` | Software Update for pacman and APT ([docs/UPDATES.md](docs/UPDATES.md)) | this repository |
| `stillo-terminal` | Terminal | [stillo-terminal](https://github.com/stillo-org/stillo-terminal) |
| `stillo-mail` | Email for Gmail, iCloud, GMX, Proton and any IMAP account (optional) | [stillo-mail](https://github.com/stillo-org/stillo-mail) |
| `stillo-files` | File manager | [stillo-files](https://github.com/stillo-org/stillo-files) |
| `stillo-monitor` | System Monitor | [stillo-monitor](https://github.com/stillo-org/stillo-monitor) |
| `stillo-backup` | File backups and restore points | [stillo-backup](https://github.com/stillo-org/stillo-backup) |
| `stillo-drivers` | Hardware detection and drivers | [stillo-drivers](https://github.com/stillo-org/stillo-drivers) |
| `stillo-agent` | AI agent overlay | [stillo-agent](https://github.com/stillo-org/stillo-agent) |
| `stillo-keyring` | The keys that sign the repository ([packaging/repo/keyring](packaging/repo/keyring)) | this repository |

## What is in this repository

- `src/core`, `src/x11`, `src/wayland`: window placement, the fallback Xorg window manager and the Wayland compositor
- `src/shell`, `src/settings`, `src/plugins`: top bar, dock, overview, Settings and the plugin host ([plugin v1 contract](data/examples/PLUGINS.md))
- `src/lock`, `src/greeter`: the lock screen and the login screen
- `src/notes`: Stillo Notes
- `src/screenshot`, `src/installer`, `src/calendar`, `src/displays`, `src/share-picker`: tools that ship in the desktop packages
- `data/`, `docs/`, `tests/`, `vm/` (the KVM test launcher), `packaging/arch/` (pacman packages) and `packaging/repo/` (the signed repository)

## Build from source

    meson setup build && meson compile -C build && meson test -C build

This repository alone builds the desktop. Laid together with the app repositories (`stillo-linux/tools/assemble-tree`), the same `meson.build` builds the whole family, and `packaging/arch/build-package` makes every pacman package. See [packaging/arch/README.md](packaging/arch/README.md) and [docs/PACKAGING.md](docs/PACKAGING.md).

What comes next and what still needs real hardware: [docs/ROADMAP.md](docs/ROADMAP.md). Contributors start with [AGENTS.md](AGENTS.md).

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). A few files keep their own permissive notices; [docs/LICENSING.md](docs/LICENSING.md) lists them.
