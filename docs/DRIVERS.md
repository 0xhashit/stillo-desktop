# Drivers (stillo-drivers)

`stillo-drivers` finds the computer's hardware, recommends the drivers it needs, installs them and keeps the driver
modules in step with every installed kernel. It is its own package. With it installed, Settings gets a **Drivers**
page in the Hardware section, the app library gets a **Drivers** entry that opens that page, and Software Update shows a
Drivers row. Stillo Linux installs it; on Manjaro or Arch install it with `pacman -U`.

## Ubuntu and Debian

Settings reads the same status on all systems. Ubuntu maps `ubuntu-drivers devices` choices to PCI
addresses. Debian uses `nvidia-detect` when available and matches firmware by hardware vendor.
Both use APT for installation, check for missing DKMS headers, and show restart prompts. A Debian
system may need non-free and non-free-firmware enabled for some devices. Stillo never enables those
components on an existing system. Secure Boot can require manual key enrollment.

## Arch and Manjaro

- **Detection.** Every PCI and USB device from sysfs, named with `lspci` and hwdata's `usb.ids`, with the kernel
  driver bound to it. The main page shows graphics, Wi-Fi, Ethernet, Bluetooth, sound, cameras, fingerprint readers and
  the processor; **All Devices** lists everything. Each device has a details page.
- **Graphics and network drivers.** On Manjaro, Manjaro's own database (`mhwd -l -d --pci`) supplies the choices
  (video-nvidia, video-nvidia-580xx, video-linux, hybrid-*, network-broadcom-wl ...) and installs them with
  `mhwd -i` / `mhwd -r`. Elsewhere Stillo's rules decide:
  - NVIDIA Turing and newer: `nvidia-open` for `linux`, `nvidia-open-lts` for `linux-lts`, `nvidia-open-dkms` plus
    headers when another kernel is installed, with `nvidia-utils`, `nvidia-settings`, `libva-nvidia-driver`,
    `lib32-nvidia-utils` (when 32-bit games are set up) and `nvidia-prime` on hybrid laptops. Recommended.
  - NVIDIA Maxwell, Pascal, Volta (580xx) and Kepler (470xx): the legacy DKMS driver, recommended only when the
    distribution packages it; from the AUR it is offered through yay in a terminal and Nouveau/NVK is recommended.
  - NVIDIA generations come from NVIDIA's `supported-gpus.json` when `nvidia-driver-assistant` is installed, else
    from PCI ID ranges.
  - AMD and Intel: Mesa with Vulkan (`vulkan-radeon`, `vulkan-intel`) and video decoding (`intel-media-driver`, or
    `libva-intel-driver` before Broadwell). Virtual machines: Mesa.
- **Firmware and extras.** Processor microcode, the split `linux-firmware-*` package for each device's maker (only
  when the whole `linux-firmware` is not installed), Sound Open Firmware for laptop sound chips, Broadcom `wl` for
  cards the open drivers cannot run, `switcheroo-control` on hybrid graphics, QEMU/VirtualBox/VMware guest tools,
  BlueZ when there is a Bluetooth adapter, and `fprintd` for fingerprint readers (offered, not recommended).
- **Install Recommended** installs a driver for every device that has none of its options installed, every
  recommended extra and every missing kernel module. It never replaces a driver that another option already installed;
  switching is done on the device's page, one device at a time, after a question.
- **Switching graphics drivers** removes the old stack, installs the new one, removes or restores the `kms` hook in
  `/etc/mkinitcpio.conf` (it would load Nouveau before the NVIDIA driver; the old file is kept as
  `mkinitcpio.conf.stillo-drivers`), rebuilds the initramfs and asks for a restart. The previous choice is remembered:
  if the screen stays black, press Ctrl+Alt+F3, sign in and run `sudo stillo-drivers undo`.

## Keeping drivers up to date

Driver packages update with the rest of the system (Software Update on Stillo Linux, `pacman -Syu` or Manjaro's
updater elsewhere). What a plain update does not do is give a **new kernel** the modules the other kernels have:
`linux74` without `linux74-nvidia-open` boots to a black screen. So:

- `97-stillo-drivers.hook` runs after every transaction that touches a kernel or kernel modules. When a kernel lacks
  modules it starts `stillo-drivers-sync.service`, which waits for pacman's lock and installs them (Settings switch
  "Keep drivers in step with kernels", `auto_sync` in `/etc/stillo/drivers.conf`). The rule is generic on Manjaro:
  every `linuxNN-<module>` one kernel has, every installed kernel gets, when the repositories have it. Headers are
  added for DKMS drivers.
- stillo-updates calls `stillo-drivers sync` after each update, inside its own lock, and shows a driver change in its
  restart prompt (`need=driver`, never kexec).
- `stillo-drivers-scan.service` (boot) and `stillo-drivers-scan.timer` (daily) post a notice when something new is
  recommended, such as a new graphics card; `stillo-drivers-notify.path` shows it to the signed-in person and opens
  the page. Drivers are never switched without the person.

## Files

| File | What |
|---|---|
| `data/drivers/stillo-drivers.in` | the helper (Python): detection, rules, mhwd, jobs; `/usr/lib/stillo/stillo-drivers`, linked from `/usr/bin` |
| `data/drivers/*.service.in`, `*.timer`, `*.path`, `97-stillo-drivers.hook.in` | scan, sync and notice units, the pacman hook |
| `data/drivers/org.stillo.drivers.policy.in` | polkit action `org.stillo.drivers.manage` (auth_admin_keep) |
| `data/drivers/drivers.conf` | `auto_sync`, `notify` |
| `src/settings/drivers.c` | Settings > Drivers |
| `packaging/arch/PKGBUILD` | `package_stillo-drivers`, `_drivers_files`, `stillo-drivers.install` |

## Helper

```
stillo-drivers status                  # key=value lines (device=, option=, extra=, gap=, todo=)
sudo stillo-drivers install SLOT OPTION
sudo stillo-drivers extra ID...
sudo stillo-drivers recommended
sudo stillo-drivers sync
sudo stillo-drivers undo
stillo-drivers --dry-run COMMAND       # prints what would run; needs no rights
```

Lab variables (ignored when root): `STILLO_DRIVERS_ROOT` (a fake tree with `sys/`, `proc/cpuinfo`, `names`,
`virt`), `STILLO_DRIVERS_INSTALLED` and `STILLO_DRIVERS_REPO` (package name lists), `STILLO_DRIVERS_BACKEND=stillo`
(skip mhwd), `STILLO_DRIVERS_RUN`. Settings honours `STILLO_DRIVERS_HELPER`, `STILLO_DRIVERS_DRY_RUN=1` and
`STILLO_SETTINGS_SIZE=WxH` (bigger window for screenshots).
