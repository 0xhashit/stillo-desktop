# Saved passwords and keys in Stillo

Stillo uses GNOME Keyring as its Secret Service today. This page covers what was broken, how it works now, how to
check it, and the plan for Stillo's own Secret Service.

## What was broken (found 2026-12-10 on beast)

With GDM, the keyring itself was fine: `/usr/lib/pam.d/gdm-password` runs `pam_gnome_keyring`, the systemd user
socket starts `gnome-keyring-daemon --components=pkcs11,secrets`, and the login keyring was unlocked. Apps that
call libsecret directly (git-credential-libsecret, GNOME Online Accounts, Telegram) worked. The failures were:

1. **Browsers and Electron apps did not use the keyring at all.** Chromium decides by `XDG_CURRENT_DESKTOP`, and
   so does Electron's `safeStorage`. Only a known desktop (GNOME, KDE, XFCE, Cinnamon, Pantheon, Deepin, UKUI,
   LXQt, COSMIC, Unity) gets the Secret Service. `Stillo` is unknown, so Chrome, Chromium, VS Code, Slack, Signal,
   Bitwarden, GitHub Desktop, the Claude and ChatGPT apps and others fell back to `basic_text`, which means
   passwords and cookies stored with a fixed key, or apps that refused to save sign-ins. A lab check gave
   `backend=basic_text available=false` with `Stillo` and `backend=gnome_libsecret available=true` with
   `Stillo:GNOME`, against the same unlocked keyring.
2. **No SSH agent.** Since GNOME Keyring 46 the keyring daemon has no SSH component. `gcr-ssh-agent` (from gcr-4)
   replaces it, through `gcr-ssh-agent.socket`, which was disabled on beast. `SSH_AUTH_SOCK` was unset in the session.
3. **Flatpak apps had no Secret portal.** `stillo-portals.conf` did not name `gnome-keyring` for
   `org.freedesktop.impl.portal.Secret`.
4. **Stillo's login screen would not unlock the keyring.** greetd's `/etc/pam.d/greetd` has no `pam_gnome_keyring`.

### Data loss this caused (found 2026-12-12)

Chromium-based browsers delete saved logins they cannot decrypt (feature `ClearUndecryptablePasswords`, enterprise
policy `DeletingUndecryptablePasswordsEnabled`, pref `password_manager.clearing_undecryptable_passwords`). Chromium's
"Mathias" profile on beast lost logins this way: 43 keyring-encrypted ones survive, and the file still holds the
addresses of 47 sites that are gone. The pref was set, but which key the lost entries had used cannot be recovered;
a read-only raw-disk scan found no copies.

What the private lab (`~/.cache/stillo-password-lab/`, own HOME, D-Bus, throwaway keyring, Xvfb, 3 GB cap) showed
with Chromium 158 on 2026-12-13:

- Chromium 158 asks the Secret Service for its key whatever `XDG_CURRENT_DESKTOP` says: a login saved in GNOME was
  read and filled under `Stillo`, `Stillo:GNOME` and `GNOME`. Logins saved under `basic_text` (empty-password key)
  are still read with the keyring. The desktop name alone no longer switches stores for Chromium.
- The deletion happens when the profile's key does not match the keyring's: the "Chromium Safe Storage" item is
  missing or new (fresh or reset keyring, keyring not running), or the profile was made with KWallet or another
  keyring. With `--enable-features=ClearUndecryptablePasswords` the login was deleted on the next start. Google
  Chrome and Chromium builds with field trials can have the feature on without the switch.
- Both `--password-store=gnome-libsecret` and the policy `DeletingUndecryptablePasswordsEnabled: false` kept the
  login. Chromium 158 and Chrome 148 show the policy as applied (Platform, Machine, Mandatory, OK) on Linux.

What Stillo does about it:

- The `stillo` package installs `stillo-keep-passwords.json` (the policy above) into `/etc/chromium`,
  `/etc/opt/chrome`, `/etc/brave` and `/etc/opt/edge` `policies/managed`. It works in every session, GNOME and KDE
  included. Side effect: the browser menu says "Managed by your organization". Logins a browser cannot decrypt stay
  in its database (unreadable until the right keyring is back) instead of being deleted.
- At login, before the shell or any app starts, `stillo-core` copies every Chromium-family profile's `Login Data*`
  files and `Local State` to `$XDG_STATE_HOME/stillo/browser-logins/<browser>/<time>/` (only when they changed,
  newest 10 kept, mode 0700), then checks the Secret Service in a thread: it is started through D-Bus, and a locked
  default keyring gets its "Unlock Login Keyring" prompt right away. A missing Secret Service is logged. Code:
  `src/core/browser-guard.c`, test: `tests/browser-guard.c`.

Install paths:

- Fresh install from the ISO: no old profiles; the keyring is created and unlocked at login. No risk.
- Adding Stillo to a system that used GNOME, XFCE, Cinnamon or Budgie: same GNOME Keyring and key. No change.
- Coming from i3, sway, Hyprland or another desktop Chromium did not recognise: the profile used `basic_text`;
  Chromium 158 still decrypts those logins with the keyring present (the lab cleanup did not flag them).
- Coming from KDE: the profile's key is in KWallet, which Stillo does not run. Those logins are unreadable in
  Stillo, but the policy keeps them, and they work again in Plasma. Not handled yet: starting such a browser
  with `--password-store=kwallet6` in Stillo.
- Keyring not running or not unlocked: the prompt appears at login; if the person cancels it, the browser cannot
  read its logins in that session, but the policy keeps them.

Read-only check of a profile: copy `Login Data`, open the copy with `sqlite3 'file:...?immutable=1'`, and try
`v11` entries with PBKDF2-SHA1(`secret-tool lookup application chromium`, `saltysalt`, 1 round, 16 bytes),
AES-128-CBC, IV of 16 spaces. Count entries with valid padding; never print the values.

KWallet is installed on beast as a dependency of some apps. It only provides `org.kde.secretservicecompat` and is
never started by Stillo. Stillo does not use or configure it.

## How it works now

| Part | Where |
|---|---|
| `XDG_CURRENT_DESKTOP=Stillo:GNOME`. Stillo comes first, so `stillo-portals.conf` and `stillo-mimeapps.list` still win. Budgie and Pantheon use the same pattern. Stillo's own checks use `fg_stillo_session()` | `src/core/main.c`, `src/shell/shell.h` |
| SSH agent: if `SSH_AUTH_SOCK` is unset and `org.stillo.desktop ssh-agent` is true (the default), start `gcr-ssh-agent.socket` for this login. This uses `systemctl --user start` and never `enable`. Without a user manager, run `gcr-ssh-agent` as a child of the session. Then export `SSH_AUTH_SOCK=$XDG_RUNTIME_DIR/gcr/ssh` to apps, D-Bus activation and systemd | `src/core/main.c` (`start_ssh_agent`) |
| Secret portal for sandboxed apps | `data/themes/stillo-portals.conf`, `stillo-wayland-portals.conf` |
| Unlock at login with Stillo's login screen: PAM service `stillo-greeter` = greetd's checks + `pam_gnome_keyring` (auth, password, `session auto_start`) | `data/pam/stillo-greeter`, `data/greeter/greetd.toml.in` |
| Unlock at login with GDM: no change needed; GDM's own PAM files already do it | `/usr/lib/pam.d/gdm-password` |
| Unlock prompt when the keyring is locked (automatic login, changed password): `gcr-prompter`, D-Bus activated, shown as a normal window | gcr |
| Package: `stillo` now depends on `gnome-keyring gcr-4 libsecret`. `stillo-greeter` ships `/etc/pam.d/stillo-greeter` | `packaging/arch/PKGBUILD` |

To keep your own agent (for example `ssh-agent.socket` or gpg-agent), set `SSH_AUTH_SOCK` in `~/.profile` /
environment.d, or turn the agent off:
`DCONF_PROFILE=/usr/share/stillo/dconf-profile gsettings set org.stillo.desktop ssh-agent false`.

If you change your login password with `passwd` instead of at the login screen, the keyring password stays the
old one. Change it in Seahorse ("Passwords and Keys").

## Checking a session

```bash
echo $XDG_CURRENT_DESKTOP $SSH_AUTH_SOCK          # Stillo:GNOME /run/user/1000/gcr/ssh
busctl --user get-property org.freedesktop.secrets /org/freedesktop/secrets/collection/login org.freedesktop.Secret.Collection Locked   # b false
ssh-add -l                                        # "The agent has no identities." or your keys
```

In Chrome, `chrome://version` shows no `--password-store` flag, and saved passwords survive a restart.

## Lab (never the live session)

Lab scripts: `~/.cache/stillo-keyring-lab/lab-outer.sh` and `lab.sh`. Edit `S=` in both and build into
`$S/prefix` first. They run a nested Stillo Wayland session on Xvfb with its own HOME, `XDG_RUNTIME_DIR` and session bus,
and a throwaway keyring unlocked with a test password. Set `XDG_RUNTIME_DIR` **before** `dbus-run-session`.
Otherwise D-Bus-activated helpers such as `gcr-prompter` inherit the real `/run/user/1000` and open on the real
screen. The lab checked the following:

- the shell starts its plugins and tray with the new desktop name
- `SSH_AUTH_SOCK` is set, and `ssh-add` / `ssh-add -l` work with a throwaway key
- Electron 44 `safeStorage` gives `gnome_libsecret`, available, with an encrypt/decrypt round trip
- the "Unlock Login Keyring" prompt appears as a window in the nested Wayland session

The lab did not check two things. Real PAM unlock at the Stillo login screen needs real passwords. Test it in the
VM guest or on beast with your OK. The `systemctl --user start gcr-ssh-agent.socket` path also needs a real
session; the lab used the fallback child process.

## Plan: Stillo's own Secret Service

Goal: a small C daemon, `stillo-secrets`, implementing `org.freedesktop.secrets` (the Secret Service API) and
`org.freedesktop.impl.portal.Secret`, so Stillo does not need GNOME Keyring. It stays optional: GNOME Keyring
remains the default until it is proven.

**Scope, in order**

1. *Storage format.* Read and write GNOME Keyring's `~/.local/share/keyrings/*.keyring` files (version 0 format:
   AES-128-CBC, key derived from the password with iterated SHA-256, hashed attributes). Then switching between
   the two daemons loses nothing, in both directions. A newer format (Argon2id + AES-256-GCM, like oo7's) can come
   later behind an explicit migration.
2. *D-Bus API.* Service, Collection, Item, Session (plain + `dh-ietf1024-sha256-aes128-cbc-pkcs7`), Prompt. Use
   libsecret's own test suite and `secret-tool` as the conformance check. Chromium, Electron and git use only a
   small subset (SearchItems, Unlock, CreateItem, GetSecrets).
3. *Unlock at login.* A small `pam_stillo_secrets.so` (pam_gnome_keyring's control protocol is internal, so not
   reused) that passes the password over a private socket in `$XDG_RUNTIME_DIR`, with the same
   lifetime rules as `pam_gnome_keyring` (auth stores the token, session hands it over, then wipes it). This is
   the only privileged-adjacent part and needs its own review, like GREETER_SECURITY.md.
4. *Prompts.* A GTK 3 prompt in Stillo's style (the lock screen's look). Also implement `org.gnome.keyring.SystemPrompter`
   so gcr-based apps prompt through it.
5. *Lock with the screen.* Optional setting: lock collections when the screen locks or after idle, and unlock with
   the same password at the lock screen.
6. *Access control.* Per-app confirmation the first time an app reads another app's item (by executable path /
   Flatpak app id). GNOME Keyring does not do this. It is the main reason to write our own.
7. *Settings page.* "Passwords & Keys": keyrings, lock/unlock, change password, per-app access list, SSH agent
   toggle (`ssh-agent` key already exists).

**Not in scope:** an SSH agent (keep gcr-ssh-agent or OpenSSH's), PKCS#11, and KWallet.

**Alternative worth checking first:** oo7 (Rust, by the GNOME/Fractal developers) already reimplements the daemon
and ships `pam_oo7.so`. GDM's PAM files on beast already reference it. Packaging oo7-daemon as the backend and
spending our effort on steps 4 to 7 may be cheaper than steps 1 to 3 in C.

**Size:** steps 1 to 3 are roughly 3 to 4k lines of C plus tests, steps 4 to 7 roughly 2k more.
