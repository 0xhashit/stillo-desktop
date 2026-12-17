# Software updates on Stillo

The complete desktop includes `stillo-updates`. Settings reads the helper's status and offers controls
for the running distribution. Existing Arch-family installations start with notifications only.
Ubuntu and Debian retain the system policy until you make an explicit choice.

## Ubuntu and Debian

Check refreshes APT and reads the native package cache with python-apt. Update Now installs upgrades
with new dependencies allowed and removals blocked. APT handles locks and keeps local configuration.
Unattended upgrades uses the distribution schedule. Security selects security origins for the current
release. All adds the base, updates and Stillo origins. Off stops automatic installation. System default
removes Stillo's policy in `/etc/apt/apt.conf.d/92stillo-policy`. The Stillo timer reads cached candidates.
Kernel buttons add an available standard or Ubuntu HWE kernel alongside installed kernels. Restart
notices follow the distribution's reboot marker and the driver helper.

## Arch and Manjaro

- **Every six hours** `stillo-updates.timer` runs `/usr/lib/stillo/stillo-updates run` as root, at low CPU
  and disk priority. It reads the Arch Linux news, then lists available updates with `checkupdates` (in its
  own copy of the package database, so the system's lists never move without an upgrade) and the known
  security fixes among them with `arch-audit --upgradable`.
- **Settings → Software Update → Install automatically** decides what happens next:
  - **Off**: nothing is installed. You still get a notification when updates are ready.
  - **Security updates** (the installer default): on a day when an update fixes a known vulnerability or brings a
    new kernel, everything is installed. Other days, nothing is installed and you are told.
  - **All updates**: everything is installed as it comes.
- **Notifications** (`stillo-updates-notify.path` in each user's systemd manager): "N updates are ready"
  (clicking opens Software Update), "Automatic updates are paused" (Arch news to read), "could not be
  installed", and "Restart to finish updating". Each is shown once and repeated at most once a day.
  Notifications can be turned off on the page.
- **Update Now** on the page does the same full update right away, with progress, and then Flatpak apps.
  **AUR packages** are updated with yay in a terminal, never in the background: AUR packages are scripts
  anyone can publish, and yay shows what changed before it builds.

### Why "Security updates" installs everything

Arch supports only whole upgrades. Updating only the vulnerable package (say, openssl) can leave other
programs linked against a library version that is gone, which breaks them. So Stillo never upgrades single
packages. "Security updates" is a schedule, not a filter: it upgrades the whole system, but only when a
security fix is waiting. Between those days the system stays as it is.

## How it avoids breaking the system

Before installing on its own, the helper checks, in this order:

1. **Arch news.** Arch posts a news item when an update needs a manual step. A news item newer than the
   last one you marked read pauses automatic updates, and the page lists it with a Read link and **Mark as
   Read**. News that only says "Update to X to prevent ..." does not pause, because pausing would hold back
   the fix it announces.
2. **Power, network and space.** It waits on battery, on a metered connection, with less than 2 GB free on
   `/` or less than 150 MB on `/boot`.
3. **Keys first.** `archlinux-keyring` is updated, then the rest right after (`pacman -Sy archlinux-keyring`
   then `pacman -Syu`), so a stale keyring cannot fail every signature.
4. **A snapshot** of a Btrfs system (`/.snapshots/update-*`, read-only, the last three kept).
5. **No interruptions.** The transaction runs under `systemd-inhibit` (no shutdown, sleep or idle while
   pacman works), and nothing restarts by itself afterwards.
6. **Afterwards** new versions of configuration files (`.pacnew`) are listed on the page. They are never
   merged automatically.

If pacman fails, the system is left as pacman left it, the reason is in `/var/log/stillo-updates.log`, and you
get a notification.

## The kernel and restarts

- The installer offers **Long-term support** (`linux-lts`, the default) or **Latest** (`linux`). Settings →
  Software Update → Kernel switches later, or keeps both. Switching installs the new kernel first, then
  removes the old one; systemd-boot entries (`/boot/loader/entries/stillo-<kernel>.conf`, from
  `/etc/kernel/cmdline`) and GRUB's menu follow through a pacman hook.
- **NVIDIA**: the driver module is built for one kernel, `nvidia-open` for `linux` and `nvidia-open-lts` for
  `linux-lts`. The installer picks the one for the chosen kernel, and a kernel switch installs the matching
  module before removing the old one (DKMS drivers build for every kernel by themselves).
- **No live patching.** A new kernel needs a restart. Until then `kernel-modules-hook` keeps the running
  kernel's modules, so USB drives and other devices keep working.
- After a kernel update you get a quiet "Restart to finish updating" notification and a button on the page.
  **Fast restart** (on by default) loads the new kernel with kexec beforehand, so the restart skips the
  firmware and boot menu. It is never used with the NVIDIA driver loaded (the GPU is not reset for a
  kexec'd kernel) or with a locked-down kernel (Secure Boot). Then it is a normal restart.
- When only system libraries changed (systemd runs a replaced library), the restart is a `systemctl
  soft-reboot`: services and the session restart, the kernel and firmware do not.

## Files

| What | Where |
|---|---|
| Helper | `/usr/lib/stillo/stillo-updates` (`data/updates/stillo-updates.in`) |
| Settings | `/etc/stillo/updates.conf` (`mode`, `notify`, `fast_restart`, `kernel`) |
| State | `/var/lib/stillo-updates/` (state, pending, security, news, pacnew, the private sync database) |
| Restart and notices | `/run/stillo-updates/restart`, `/run/stillo-updates/notice` |
| Log | `/var/log/stillo-updates.log` |
| Units | `stillo-updates.timer/.service`, `stillo-updates-mark.service`, user `stillo-updates-notify.path/.timer` |
| pacman hooks | `95-stillo-boot-entries.hook`, `96-stillo-restart-check.hook` |
| polkit | `org.stillo.updates.manage` (administrator, kept for a few minutes) |

## Not done yet

- Booting into a snapshot from the boot menu. The installer makes a Btrfs root without subvolumes, so a
  snapshot can only be copied back by hand. A subvolume layout (`@`, `@home`, `@snapshots`) and a boot entry
  for snapshots would make rollback one click.
- A Stillo repository snapshot: pinning the mirrors to a tested date of the Arch Linux Archive, so every
  Stillo system gets an update set that was tried first.
