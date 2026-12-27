---
name: stillo-desktop
description: Develop and verify the Stillo Linux desktop. Use for its C shell, Xorg and Wayland window management, toolkit integration, plugin compatibility, or reproducing desktop behavior in the project KVM.
---

# Stillo desktop development

Wayland is the main session, and new features go there. The Xorg session is a fallback that gets bug fixes only, so a check below that names both sessions needs the Xorg run when the change touches shared code or `src/x11/`.

Pick the task from the [roadmap](../../docs/ROADMAP.md). The [implementation plan](../../IMPLEMENTATION_PLAN.md) records architecture, package choices and previous experiments. Read the relevant section for the change.

## Find the owner

- **Super and windows.** Follow the input event in `src/wayland/input.c` or `src/x11/x11.c`. The app library, desktop-entry search and Xorg preview widgets live in `src/shell/`. The Wayland compositor owns the actual surface buffers, preview bounds and input hit testing. A change to a painted element often needs the matching hit test and focus path.
- **Window motion.** Follow a map, minimize or restore through the backend and the GTK library transition. Check both the normal and reduced-motion paths, an interrupted transition, and the final input focus. The session preference is `org.gnome.desktop.interface enable-animations`. For X11 toolkit preferences, check the XSETTINGS publisher as well.
- **Settings and system services.** Start in `src/settings/` and `src/displays/`. Read the service or backend state after an operation. The display rollback helper must outlive the confirmation UI. GTK preferences use the Stillo dconf profile, and VM package choices are in `vm/guest/packages`.
- **Apps and paste.** Defaults and scoped preferences are in `data/defaults/`. Exercise desktop-entry launches and MIME opening. In Terminal use two distinct synthetic strings to test CLIPBOARD and PRIMARY, and launch the configured history provider in an isolated profile.
- **Plugins.** Follow the [plugin author guide](../../data/examples/PLUGINS.md). Start from the C Resource Monitor or the JS World Clock. Keep existing API majors usable and exercise the unchanged compatibility fixture. Introduce a new contribution when its messages, failure mode and lifecycle have a test.

## Reproduce the change

From the checkout, `./vm/start --status` reports the existing guest. `./vm/start` opens its viewer, or boots and signs in when stopped. A cold boot installs the current source, runs the Meson suite and uses the selected backend. Reopening an already running viewer does not rebuild. To switch sessions on a disposable seat, save open guest work, use `./vm/start --stop`, then `./vm/start x11` or `./vm/start wayland`. The `--headless` option keeps the same graphical session available for tests.

Choose the check for the observed behavior.

| Change | Evidence |
|---|---|
| Overview, focus, minimize or restore | On an unlocked, otherwise empty guest, run `./vm/check-motion`. Review opening and closing at normal speed and a settled screenshot in both native sessions. |
| Lock, renderer or display stacking | Run `./vm/check-lock` on the two-head lab. It checks both scanouts, wrong-password rejection and authenticated return. The lab selects Pixman because a software GLES path previously left stale pixels. |
| Display arrangement, mirroring, profiles or hotplug | Run `./vm/check-displays` with both heads enabled. It drives Stillo Displays through AT-SPI, unplugs and replugs Virtual-2 through sysfs and a synthetic hotplug uevent, and restores the previous layout and profiles. `stillo-displays --list` prints identities, the matching profile and mirror sizes. |
| Wi-Fi, VPN, Bluetooth or sound in Settings | Run `./vm/check-controls [wifi vpn bluetooth sound]`. It adds lab fixtures (hwsim radios with hostapd and dnsmasq, WireGuard files, a null sink, a Bumble controller and headset), drives Settings through AT-SPI inside the seat's session and removes the fixtures afterwards. |
| Screen sharing, file pickers, notifications or drag and drop | Run `./vm/check-interop [share pick qt-pick notify dnd]`. It starts ordinary portal, Qt and GTK clients from `vm/lab-interop.py` and answers their dialogs with AT-SPI and QEMU input. `gap -` lines are known limits, not failures. |
| Default app or association | Run `./vm/check-apps`, then perform the changed operation with the actual app. The helper covers launchers, MIME selection, a VTE PTY and archive extraction. |
| Layout, file search, clipboard provider or plugin manifest | Run the relevant Meson test in the guest build. For an interactive build use `./vm/start --sync`, then Meson in the guest's `~/src/stillo`. |

For host-side fixtures use a private display, session bus and settings backend. For network and hardware work record whether the result came from a simulated service, a working guest device or a physical device. Keep reusable instructions and selected screenshots in the checkout. The VM disk, generated credentials and scratch captures belong in the private `.vm/` directory.
