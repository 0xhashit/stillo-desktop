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

Tested in the project VM and nested labs on native Wayland and native Xorg (Xwayland for X11 apps):

- **Windows and workspaces:** snapping (halves and thirds), 1 to 9 workspaces, the Super overview with
  drag to a workspace or screen, the Alt+Tab switcher, picture in picture, show desktop (every
  display or just one), hot corners, title bars for frameless apps, app profiles, trackpad gestures, game mouse capture (pointer constraints), screen sharing for browsers.
- **Shell:** top bar with Quick Settings, the notification center and calendar events; dock; app library and search;
  desktop widgets that move and resize on a grid; notifications with settings per app; Bluetooth battery levels and
  warnings; clipboard cleaning; dynamic wallpapers; lock screen; optional greetd login screen; session recovery.
- **Settings:** seven color themes, and one window for network, Bluetooth, sound, displays, keyboard and shortcuts, trackpad, users,
  notifications, default apps, fonts, plugins, widgets, updates, backups, drivers and the agent.
- **Apps:** Terminal, Files, Notes (with dictation, call transcripts and Notion sync), System Monitor, Backups, Drivers, Agent, screenshot and screen recording, installer.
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

## Verify before claiming support

Printers, VPN types other than WireGuard, real microphones and headsets, and third-party tray apps need testing
before they are advertised. The desktop's memory use (about 47 MiB for compositor and shell in the VM) should be
measured on hardware before a figure is published.
