# Backups on Stillo

The `stillo-backup` package does two jobs, and both are set up in **Settings → Backup**:

- **File backups**: your home folder (or the folders you pick), encrypted and compressed, copied to a disk
  on a schedule. The **Backups** app shows a timeline of them, and you can bring back any file or folder as
  it was.
- **System restore points**: a copy of the system (programs, `/etc` and the list of installed packages) is
  made before APT or pacman transactions. If an update breaks something, **Go Back** returns the
  system to how it was. Your own files are not touched.

## File backups

[restic](https://restic.net) does the work underneath. Each backup is a restic snapshot in a repository at
`<disk>/Stillo Backups/<host>-<user>`.

- **Encryption**: on by default. restic encrypts with AES-256. The password is kept in your keyring (Secret
  Service, schema `org.stillo.Backup`). Without a keyring, it is kept in
  `~/.config/stillo/backup-<hash>.key` (mode 0600). Without the password, nobody can read the backups,
  including you, so keep it somewhere safe.
- **Compression**: Fast (`auto`, the default), Smallest (`max`) or Off. It needs restic 0.14 or newer;
  the package needs 0.17.
- **Deduplication**: a file that did not change is stored once, however many backups contain it.
- **Schedule**: Off, Hourly (the default), Daily or Weekly. `stillo-backup.timer` in your user's systemd
  manager wakes every 15 minutes. It starts a backup only when one is due, the disk is there, and (unless
  you allow it) the computer is on mains power. A backup that was missed, for example because the disk was
  unplugged, runs as soon as it can. The disk is found by its file-system UUID, and mounted through udisks
  when it is plugged in but not mounted.
- **What is kept**: every backup from the last 24 hours, one a day for a month, one a week for a year, then
  one a month. Thinning (`restic forget --prune`) runs at most once every 20 hours.
- **Skipped**: caches (folders with a `CACHEDIR.TAG`) and the patterns under **Skipped** in Settings.
  The defaults skip `~/.cache`, the Trash, Flatpak app caches, Steam games, container images and
  `*.tmp` files.

### Restoring files

Open **Backups** (or **Settings → Backup → Browse Backups**). Choose a time on the right, go to a folder,
and select files.

- **Restore** puts them back where they were. When a file of that name is already there, you choose
  **Keep Both** (the restored copy is named `name (date)`) or **Replace** (the current file goes to the
  Trash first, so nothing is lost).
- **Restore To…** puts them in a folder you choose.

The note column shows files that are not on this computer any more, and files that changed since that
backup. Ctrl+H shows hidden files.

### Command line

```
stillo-backup --run              # back up now
stillo-backup --stop             # stop a running backup
stillo-backup --setup FOLDER --encrypt yes --compression auto   # password on stdin
```

The settings are in `~/.config/stillo/backup.ini` and the last run's state in
`~/.local/state/stillo/backup.ini`. The repository is ordinary restic: with the password,
`restic -r "<folder>" snapshots` works from any computer.

## System restore points

On Debian and Ubuntu, `80stillo-backup` receives the APT pre-install transaction stream. It saves a
dpkg inventory and the contents of a separate boot partition, excluding the EFI filesystem. The same
Btrfs or rsync storage and retention controls apply on both package systems. Choose a separate Linux
disk on ext4 or XFS. The hook skips live media and build chroots. Direct dpkg invocations bypass APT.
Rollback rejects a different package backend. A root subvolume swap requires a separately mounted home.

`/usr/lib/stillo/stillo-backup-helper` runs as root: from native package hooks and through polkit
(`org.stillo.backup.restore-points`) when you click in the app or in Settings.

- **When**: before every upgrade (`05-stillo-restore-point.hook`) and every removal
  (`05-stillo-restore-point-remove.hook`). Transactions that come within 10 minutes of a restore point
  (`min_interval`) do not make another. You can also make one by hand.
- **On Btrfs** (the Stillo Linux installer's layout, among others) a restore point is a read-only
  snapshot. It takes a moment and shares everything that did not change. With `/` on the top-level
  subvolume they live in `/.snapshots/stillo/<id>/snapshot`. With `/` on a named subvolume (`@`), they
  live in a top-level `@stillo-snapshots` subvolume. Nested subvolumes (such as `@home`) are not in them.
- **On other file systems** (ext4, xfs) a restore point is an rsync copy in `<location>/stillo-restore-points`,
  hard-linked to the previous one, so only changed files take room. These need a disk chosen under
  **Disk for restore points**, so they are off until you choose one.
- **What is in them**: the system without `/home`, `/root`, `/tmp`, `/var/tmp`, `/var/log`, the pacman
  package cache and virtual file systems. Each also records the native package inventory. When `/boot` is a separate
  partition (the EFI partition with systemd-boot), the kernels and boot images are copied too.
- **How many**: the newest 5 automatic ones are kept (3, 5, 10 or 20 in Settings). Restore points made by
  hand stay until you delete them.
- **Default**: on when `/` is Btrfs, off otherwise. If `snap-pac` or `timeshift-autosnap` is installed,
  Stillo says so, because that tool already makes snapshots before updates, and two tools would make two
  copies.

### Going back

**Go Back…** lists the packages that will change, then:

- **Btrfs with `/` mounted by subvolume name**: the current root subvolume is set aside and a writable
  copy of the restore point takes its name. The restart boots into it.
- **Everything else**: `/var/lib/stillo-backup/rollback` names the restore point, and at the next start
  `stillo-backup-rollback.service` runs early (before `sysinit.target`, with only the local file systems
  mounted). It copies the restore point back over `/` with rsync, puts back the kernels on `/boot`, and
  restarts the computer by itself (`SuccessAction=reboot`). Your home folder is left as it is.

A pending rollback can be cancelled in the app until the restart. After the restart, the app says which
restore point the system went back to.

### Settings file

`/etc/stillo/backup.conf`:

| Key | Values | Default |
|---|---|---|
| `restore_points` | `auto` (on with Btrfs), `on`, `off` | `auto` |
| `keep` | 2–50 automatic restore points | `5` |
| `location` | folder for rsync copies on non-Btrfs systems | empty |
| `min_interval` | minutes between automatic restore points | `10` |

The helper writes it, through `stillo-backup-helper set KEY VALUE`.

## Relation to stillo-updates

On Stillo Linux, `stillo-updates` made its own snapshot before an update. When `stillo-backup` is
installed, it leaves that to the pacman hook, so there is one restore point per update and it shows up in
the app.

## Tested

In a Stillo Linux test VM (Btrfs, systemd-boot): restore points from a real `pacman -Su` and `pacman -R`,
going back with an automatic restart (old package versions back, a change in `/etc` undone, home kept),
rsync copies on ext4, and Settings → Backup with an encrypted backup to a second disk. Not yet tested: the
named-subvolume swap, GRUB systems, and a real USB disk plugged in later.
