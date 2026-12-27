# Stillo login screen

`stillo-greeter` is Stillo's own login screen: a [greetd](https://sr.ht/~kennylevinsen/greetd/) greeter in Stillo's
look (Inter, blue on neutral grey, the lock screen's blurred background and clock). It ships as the separate
package **stillo-greeter** and does nothing until you turn it on. The security design is in
[GREETER_SECURITY.md](GREETER_SECURITY.md).

## What it does

- People to choose from, with their AccountsService pictures (or initials), and "Not listed?" for typing a name.
- Whatever PAM asks: password, PIN, one-time code, "Place your finger on the reader" (fprintd), smart cards.
  Wrong passwords shake the field; faillock lockouts and messages come from PAM.
- Every installed session: Stillo, Stillo on Xorg, GNOME and others from `wayland-sessions` and `xsessions`. X11
  sessions run a rootless Xorg on the session's VT through `xinit`. Each person's last session and keyboard layout
  are remembered. Someone who has not logged in here before gets Stillo on Wayland; Stillo on Xorg is a fallback.
- Keyboard layout menu (from Settings, else the system layout set with `localectl`), Accessibility menu (larger
  text, high contrast, reduce motion, Orca screen reader and wvkbd on-screen keyboard when installed), and Sleep,
  Restart and Shut Down through logind.
- Several displays: each shows the background and clock; the login card sits on the main display and moves to
  any display you click. Scale follows the display's density (a 28" 4K panel gets 1.5) unless the layout copied
  from Settings says otherwise. Displays turn off after 5 minutes without input (Settings can change this).
- Automatic login (off by default) once per boot, never for root.
- Ctrl+Alt+F1…F12 switch to text consoles.

Not yet: switching user from a running session, and remote login (RDP). See the security design for the plan.

## Pieces

| File | Role |
| --- | --- |
| `/usr/bin/stillo-greeter-session` | greetd's command, run as the `greeter` user; falls back to `agreety` (text login) after three failed starts |
| `/usr/lib/stillo/stillo-greeter-compositor` | small wlroots 0.20 kiosk compositor: layer-shell, popups, keyboard and pointer, nothing else |
| `/usr/lib/stillo/stillo-greeter` | the login screen (GTK 3 + gtk-layer-shell); speaks greetd's IPC |
| `/usr/lib/stillo/stillo-greeter-run`, `stillo-greeter-x11` | start the chosen session as the person, after PAM accepted them |
| `/usr/lib/stillo/stillo-greeter-config` | the only writer of the settings, through pkexec (admin password) |
| `/usr/bin/stillo-greeter-setup` | turns Stillo's login screen on or off |
| `/etc/stillo/greeter.conf` | settings (Settings > Login Screen writes them) |
| `/etc/stillo/greeter/` | pictures, `displays.conf`, `autologin` |
| `/var/lib/stillo-greeter/state` | last person, their session and layout (owned by `greeter`) |

## Turning it on

    sudo pacman -S --needed greetd greetd-agreety
    sudo pacman -U packaging/arch/out/stillo-<version>.pkg.tar.zst packaging/arch/out/stillo-greeter-<version>.pkg.tar.zst
    sudo stillo-greeter-setup enable
    reboot

`enable` keeps a copy of greetd's own configuration (`/etc/greetd/config.toml.before-stillo`), remembers the display
manager that was in use (gdm), disables it and enables greetd. Nothing changes before the reboot.

## Going back

From the login screen's text console (Ctrl+Alt+F3, log in) or from a desktop terminal:

    sudo stillo-greeter-setup disable
    reboot

This restores greetd's configuration, disables greetd and enables the previous display manager again. Removing the
stillo-greeter package while it is in use runs the same step first. `stillo-greeter-setup status` shows what is set.

## Customizing

Settings > Login Screen: appearance, background and logo, clock, list of people and hidden people, typing a name,
power menu, default session, keyboard layouts, automatic login, display arrangement ("Use Current Layout" copies
this session's modes, scales, positions and main display), turning displays off, and accessibility at startup.
Each change asks for an administrator's password (kept for a few minutes).

## Saved passwords (GNOME Keyring)

Logins through this screen use the PAM service `stillo-greeter` (`/etc/pam.d/stillo-greeter`, set by
`[general] service` in the greetd config that `stillo-greeter-setup enable` writes). It runs the same checks as
greetd's own file plus `pam_gnome_keyring`, so the login password unlocks the login keyring. With automatic login
there is no password, so the keyring asks the first time an app needs it. If greetd was enabled with an older
Stillo, run `sudo stillo-greeter-setup enable` again to pick this up. See [KEYRING.md](KEYRING.md).

## Fingerprint, smart cards

Add the PAM module to `/etc/pam.d/stillo-greeter`, for example `auth sufficient pam_fprintd.so` above the
`auth include` line. The login screen shows PAM's messages and waits while the reader is active.

## Testing without touching the real login screen

A private nested lab runs the compositor with `WLR_BACKENDS=x11` on its own Xvfb, its own `XDG_RUNTIME_DIR`, a
private system bus (fake AccountsService and logind) and a fake greetd that accepts one test password:
`~/.cache/stillo-greeter-lab/{up.sh,stop.sh,xin.py,fake-greetd.py,fake-system.py,demo-users.c}`. Real PAM, real
accounts and real displays are never used.
