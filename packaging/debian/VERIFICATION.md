# APT qualification record, 17 December 2026

These are local test builds for amd64. No distribution or website was published.

| Release | Stillo version | Package build tests | Native APT simulation | Offline install and boot |
| --- | --- | --- | --- | --- |
| Ubuntu 24.04 | 0.1.0+git20261217114043-1~noble1 | 31 passed, 1 skipped | 14 packages | Passed, UEFI ext4 and Btrfs |
| Ubuntu 26.04 | 0.1.0+git20261217114213-1~resolute1 | 30 passed, 1 skipped | 14 packages | Pending |
| Debian 13 | 0.1.0+git20261217114215-1~trixie1 | 30 passed, 1 skipped | 14 packages | Pending |

The GitHub Accounts test skipped in the package builds. The native Manjaro suite passed all 32 tests.
The pacman build produced 12 packages. The desktop metapackage depends on Updates, Drivers and Backup.
The VM launcher suite passed all 37 tests. All three suite catalogs were tested with temporary keys,
including a real download with Ubuntu's APT and rejection of a modified package. Chromium checked Arch,
a ready Ubuntu catalog, an absent suite and a Debian catalog still in testing.

## Ubuntu 24.04 KVM checks

- The final ISO was assembled from the clean Ubuntu staging root with the final packages, Xinit, Xauth
  and the SVG loader. SHA-256 for `stillo-noble-0.1.0+git20261217114043-1~noble1-amd64.iso` is
  `64528f5016c7249729a4bfe2ddc464ba326e413bd5c06ccf2b6502bef4f3ee84`.
- A diskless boot opened the Wayland desktop and installer. The independent Ubuntu source-build lab
  exercised the Settings pages for updates, drivers and backups on native Wayland and Xorg. Both
  passed launcher, default app, terminal PTY and archive extraction checks.
- Both installation runs used a temporary 32 GiB disk and no network. The installer reported the
  expected warning about downloading optional apps and drivers. The disk-only boots verified GRUB,
  the initramfs, login, package versions, dpkg consistency and the installed helpers.
- The Btrfs test installed a local package through APT, verified the pre-install snapshot and boot files,
  rolled back, rebooted and checked that the package and its system file disappeared. The test file under
  home survived. Ext4 correctly requested a separate restore-point location.
- Another disposable install detected and upgraded a package from version 1 to 2 with the real
  `stillo-updates check` and `upgrade` commands against a temporary signed APT source. Security, All, Off
  and System default were exercised. The final choice removed the Stillo policy drop-in.
- Hardware testing is pending. The VM exercised driver discovery and a dry run. Verify actual graphics
  driver changes, module signing and recovery on hardware. Test BIOS boot, encryption, unattended
  upgrades on a schedule and a separate rsync restore disk before broad release. Installation from
  this APT image requires Secure Boot off.

See [the build guide](README.md) for reproduction and the remaining release checks.
