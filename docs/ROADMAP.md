# Roadmap

Where Stillo stands in December 2026 and what comes next. Feature details live in the docs next to this file and in
[IMPLEMENTATION_PLAN.md](../IMPLEMENTATION_PLAN.md).

## Debian and Ubuntu rollout

Signed packages for Ubuntu 24.04, Ubuntu 26.04 and Debian 13 on amd64 are published on stillo.org.
`stillo-desktop` and the login screen install from that repository in a clean container of each release. A full
desktop session from those packages, recovery and drivers on real hardware still need checking. The live image
stays in testing until offline installer boots pass too.
See the [build and qualification steps](../packaging/debian/README.md).

## Working today

Wayland is the main session. Xorg is a fallback that gets bug fixes only. Tested in the project VM and nested labs
on both (Xwayland for X11 apps):

- **Windows and workspaces:** snapping (halves and thirds), 1 to 9 workspaces, the Super overview with
  drag to a workspace or screen, the Alt+Tab switcher, picture in picture, show desktop (every
  display or just one), hot corners, title bars for frameless apps, app profiles, trackpad gestures, game mouse capture (pointer constraints), screen sharing for browsers.
- **Shell:** top bar with Quick Settings, the notification center and calendar events; dock; app library and search;
  desktop widgets that move and resize on a grid; notifications with settings per app; Bluetooth battery levels and
  warnings; clipboard cleaning; dynamic wallpapers; lock screen; optional greetd login screen; session recovery.
- **Settings:** seven color themes, and one window for network, Bluetooth, sound, displays, keyboard and shortcuts, trackpad, users,
  notifications, default apps, fonts, plugins, widgets, updates, backups, drivers and the agent.
- **Apps:** Terminal, Files, Notes (with dictation, call transcripts and Notion sync), Mail (optional), System Monitor, Backups, Drivers, Agent, screenshot and screen recording, installer.
- **Distribution:** pacman and APT packages, built and signed on GitHub after every change and published on stillo.org, and the Stillo Linux image.

## Next

1. **Real hardware.** Most behaviour is verified in VMs only. Check Wi-Fi roaming, Bluetooth headsets, suspend and
   wake, brightness, battery, mixed-DPI and hotplugged displays, NVIDIA and hybrid graphics on real laptops and
   desktops, and a full install from the ISO on real disks (BIOS and UEFI, LUKS, Btrfs).
2. **Public release.** Publish the `-git` packages to the AUR (`packaging/aur`), and build the ISO from GitHub
   Actions for every release.
3. **Display placement.** Put the top bar and dock on the preferred display that Settings > Displays saves.
4. **Login and sessions.** Switch user and remote login (RDP) in the login screen.
5. **Secrets.** Stillo's own Secret Service, so saved passwords no longer depend on GNOME Keyring.
6. **Apps.** Files: phones over MTP and NAS browsing on real networks. Agent: real provider sign-ins and voice input
   on hardware. System Monitor: a Ctrl+Shift+Esc shortcut.
7. **Install:** Btrfs subvolumes (`@`, `@home`) in the installer.

## Retiring the Xorg session

Decided on 27 December 2026: new features target Wayland, and the Xorg session stays as a fallback until everything
here is met on real hardware. Results from a VM or a nested lab do not count. Removing it is the maintainer's decision.

**Seen so far**, from the system log of one desktop (RTX 3080 Ti, driver 620, a 3440x1440 and a 3840x2160 display at
150%), 9 to 27 December 2026:

- Stillo on Wayland was the daily session, with one run of more than four days. No lost GPU renderer was logged.
- From 9 December on, logged session ends turned both displays off first, and the next login came up. The
  stair-step tearing of 9 December has not come back since, as its user confirmed on 27 December.
- The panel crashed 29 times in the dock's teardown, typically when a display that went dark while locked came
  back. It restarted by itself. Fixed in `dock.c` on 27 December and checked in a nested lab, not yet on that desktop.
- It went to sleep and woke four times. The panel crashed the same way on at least three of those wakes.

**Still to prove:**

| What | Done when |
| --- | --- |
| NVIDIA: leaving the session | Ten logouts and session switches on a desktop with two displays, including to GNOME, with a clean picture on both every time |
| NVIDIA: daily use | Two weeks without a compositor or panel crash, a frozen display or corrupted windows |
| Displays that sleep, unplug or change | Lock until the displays turn off, unplug and replug, and change scale, ten times each, with the panel, dock and windows still in place |
| Suspend and wake | Twenty cycles each on an NVIDIA desktop, an Intel or AMD laptop and a hybrid laptop |
| Hybrid laptop (Intel or AMD with NVIDIA) | Internal and external displays work, including ports wired to the NVIDIA GPU. Chromium and an Electron app draw cleanly |
| Two-GPU MacBook Pro (2015) | Chromium draws cleanly with the Xwayland workaround in `src/core/gpu-quirk.c` |
| Laptop basics | Brightness, lid, touchpad gestures, battery and mixed scales with an external display |
| Screen sharing | A window and a full screen shared from Firefox and Chromium in a real call |
| Games and full screen | A Proton game and a native game: pointer lock, resolution changes and Alt+Tab |
| Accessibility and input | Orca, the on-screen keyboard, and an input method for Chinese or Japanese |
| No reason left to choose Xorg | No open bug whose only answer is "use the Xorg session", through one public release |

**When it goes:** remove `src/x11/`, the Xorg paths in the shell, the session file and its packages (`i3lock`, `xclip`,
`xcompmgr`). Keep Xwayland and the tray bridge for X11 apps. The login screen must still start other desktops' Xorg
sessions, and anyone whose remembered or automatic session is `stillo-x11` must land in `stillo-wayland`.

## Verify before claiming support

Printers, VPN types other than WireGuard, real microphones and headsets, and third-party tray apps need testing
before they are advertised. The desktop's memory use (about 47 MiB for compositor and shell in the VM) should be
measured on hardware before a figure is published.
