# Stillo login screen: security design

Status: built 2026-12-09 (src/greeter/, package stillo-greeter); lab-tested with a fake greetd only. Nothing here replaces GDM on its own; switching is a manual, reversible step.

## Goal

A light login screen in Stillo's look (user list with pictures, password, session choice, power, accessibility,
keyboard layout, several displays) that is at least as safe as GDM. The rule behind every choice below: **the code we
write never decides whether someone is allowed in, and every failure ends at a locked screen, never at a session.**

## Pieces and who runs them

| Piece | Runs as | Job | Trusted? |
| --- | --- | --- | --- |
| `greetd` (upstream, Arch `extra`) | root | Talks to PAM, registers the session with logind, starts the session as the user | Yes, the only privileged part at login |
| `stillo-greeter-compositor` (ours, wlroots 0.20) | `greeter` (unprivileged system user) | Draws the screens, keyboard and pointer, nothing else | No |
| `stillo-greeter` (ours, GTK 3) | `greeter` | The login screen itself; talks to greetd over its socket | No |
| `stillo-greeter-config` (ours, tiny) | root via polkit (admin password) | Writes the login screen's settings from Stillo Settings | Small, validates everything |

We write **no setuid code and no PAM module**. greetd is ~3k lines of Rust, used by many distributions, and does the
privileged part. The greeter can only ask greetd "start a login for user X", pass PAM's questions and answers
through, and, after PAM says yes, "start this command". That command runs as the authenticated user, so even a
fully compromised greeter gains nothing it could not get by typing the right password.

## No bypass paths

- Authentication is entirely PAM via greetd (`/etc/pam.d/stillo-greeter`: greetd's checks plus the optional
  `pam_gnome_keyring`, which only receives the password to unlock the login keyring). The greeter never compares passwords, never
  caches them and never sends `start_session` before greetd answers `success` to the whole conversation.
- The PAM conversation is handled generically: secret prompts (password, PIN), visible prompts (username, OTP),
  and info/error messages. So the normal PAM stack works unchanged: `pam_faillock` lockouts, `pam_fprintd`
  fingerprint ("Place your finger"), `pam_pkcs11`/`pam_sss` smart cards, `pam_u2f` keys.
- The compositor has **no shortcuts that run anything**: no terminal, no launcher, no overview, no Xwayland, no
  clipboard manager protocols (data-control), no screen capture protocols, no output management protocol. The only
  keys it handles itself are Ctrl+Alt+F1..F12 (switch VT, so a text console stays reachable for recovery).
- The greeter offers no file dialogs, no "open with", no help browser and no network settings, which are the usual
  escape routes from login screens.
- Only one client runs: the compositor starts the greeter (and, if asked, the screen reader or on-screen keyboard
  from a fixed list of absolute paths) and exits when the greeter exits.

## Fail closed and crashes

- Any greetd IPC error, unexpected reply or timeout cancels the login attempt (`cancel_session`) and returns to the
  user list.
- If the greeter or compositor crashes, the compositor turns the displays off and exits; greetd notices and starts
  a new greeter. No session is started on a crash path.
- `stillo-greeter-session` (the command in greetd's config) falls back to greetd's text greeter `agreety` when
  the graphical greeter fails to start three times in a row (for example a driver problem), so you always get a
  working, still PAM-protected login instead of a black screen.
- Displays are turned off before the compositor exits (the fix from the 2026-12-09 NVIDIA incident in stillo-core),
  and SIGTERM on any thread ends the event loop cleanly.

## Secrets in memory

Every request to greetd is built in an `mlock`ed, `MADV_DONTDUMP` buffer, written once and wiped right after, also
on cancel and on error. The text field is GTK's own, whose buffer wipes the memory it frees; it is cleared as soon
as the answer is sent. Core dumps are disabled for the greeter process
(`prctl(PR_SET_DUMPABLE, 0)`). Nothing typed is logged; `WAYLAND_DEBUG` and `G_MESSAGES_DEBUG` are cleared by the
wrapper.

## What the greeter can read

- User list: AccountsService over D-Bus (the same public list GDM uses) and `/etc/passwd` for UID >= `UID_MIN`,
  never system or `nologin` accounts. Pictures come only from AccountsService (`/var/lib/AccountsService/icons`):
  the greeter user cannot read home folders, and should not.
- Its own state (last user, last session per user) in `/var/lib/stillo-greeter/`, owned by `greeter`. It is only
  a hint for preselection and is validated against the real user and session lists.
- Settings in `/etc/stillo/greeter.conf` (root-owned, read-only for the greeter).

## Changing settings safely (Settings > Login Screen)

Stillo Settings never writes system files directly. It calls `stillo-greeter-config` through `pkexec` with a polkit
action that needs an administrator password (`auth_admin_keep`). The helper:

- accepts only a fixed list of keys with checked values (booleans, enums, layout names matching `[a-z0-9_()+-]`);
- receives a chosen background or logo as a PNG that Settings decoded and re-encoded as the user, checks only its
  size and signature (no image decoding as root), and stores it in the root-owned `/etc/stillo/greeter/`, so the
  greeter never reads a user's files and no symlink tricks apply;
- writes atomically (temp file + rename) and keeps the previous file as `.bak`.

Customizable: background, light/dark, logo, accent, show or hide the user list, hidden users, default session,
keyboard layouts, accessibility defaults, the display layout, autologin.

## Session management

- Sessions come from `wayland-sessions` and `xsessions` desktop files (only `Exec` of installed, readable files
  under the system data dirs). X11 sessions start through `stillo-greeter-x11`, which runs Xorg rootless on the
  session's own VT via `xinit` (no root Xorg).
- logind seats: greetd runs on seat0; the session is registered with logind by `pam_systemd` (class `user`), the
  greeter as class `greeter`.
- **Autologin** is off by default, uses greetd's `initial_session` (runs once per boot, so logging out shows the
  greeter, not a new automatic login), is refused for root and for accounts with UID < `UID_MIN`, and can only be
  set through the admin-protected helper.
- **Switch user**: greetd runs one greeter per VT and has no built-in "switch user". Plan (not built yet): Stillo's lock screen
  gets "Switch user", which locks the current session and starts a second greeter instance on a free VT through a
  `stillo-greeter@ttyN.service` template. Phase 2, after the base greeter is proven.

## Display control

Settings > Displays gets "Use on the login screen", which sends the current layout (positions, modes, scales,
primary) through the helper into `/etc/stillo/greeter/displays.conf`. The compositor applies it only when every
named connector and mode exists; otherwise it uses each display's preferred mode and a computed scale. It never
sets KMS properties beyond mode, position, scale and enabled.

## Remote login (off by default)

Not part of the first build. Proposal: an opt-in `stillo-remote-login` using an RDP server with TLS and NLA only,
bound to the LAN interface, authenticated through the same PAM stack with faillock, never root, and with a firewall
note in the docs. XDMCP is unencrypted and will not be offered. This needs your decision on the RDP server
(xrdp from the AUR, or a wlroots RDP backend) before any work.

## Switching and rolling back

The package changes nothing that is enabled. `sudo stillo-greeter-setup enable` saves greetd's config, writes
Stillo's, disables the current display manager and enables greetd, for the next boot. Roll back from any text
console (Ctrl+Alt+F3, sign in) with `sudo stillo-greeter-setup disable`. Details in docs/GREETER.md.

## Testing

Nested labs only (Xvfb + wlroots X11 backend, private D-Bus, a fake greetd that speaks the IPC and accepts a fixed
test password, so no real PAM or real account is ever used). The VM guest only after you agree. Never on beast's
real screens.
