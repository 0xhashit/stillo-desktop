# Stillo test VMs

`./vm/start` runs the existing Ubuntu source-build lab. It accepts `wayland` or
`x11`. Use `./vm/start stillo` for the separate Stillo Linux guest.

## Stillo Linux

The launcher boots the latest dated Stillo image in `iso/out/` and checks the
adjacent `.sha256` file when present. To test a different build, pass
`--iso /path/to/stillo-YYYY.MM.DD-x86_64.iso` on a cold boot. In a separate
desktop checkout this is also how to use the ISO from the Linux checkout.

The host needs Python 3.11+, KVM, QEMU with SPICE, x64 edk2 firmware under
`/usr/share/edk2/x64`, and either remote-viewer or spicy for interactive use.
The guest gets four virtual CPUs and 6 GiB RAM. Its firmware, private sockets,
optional disk and screenshots live under `.vm/stillo-linux/`. No host directory
is mounted. Guest networking uses user-mode NAT with no forwarded ports.

```sh
./vm/start stillo --headless
./vm/start stillo --status
./vm/start stillo --exec /usr/bin/pacman -Q gtk3
./vm/start stillo --capture
./vm/start stillo
./vm/start stillo --stop
```

Headless live boots wait for the Wayland shell and installer. Omit
`--headless` to watch the boot or reconnect. Closing the viewer leaves the VM
running. The guest agent runs `--exec` commands as **guest root** and returns
their exit status. Save work before stopping. The default live session has no
install disk and loses changes at shutdown.

To exercise the installer, cold boot with `./vm/start stillo --install`.
This attaches a dedicated 32 GiB qcow2 disk, created once with qemu-img.
Complete the installation in the viewer, shut down, then boot with
`./vm/start stillo --disk`. Subsequent live boots omit that disk.

## Check an offline installation

```sh
./vm/start stillo --check-install --iso /path/to/stillo-YYYY.MM.DD-x86_64.iso
```

This headless check needs the image, its adjacent `.sha256` and `.packages`
files, and temporary space for a 32 GiB sparse disk. Without `--iso` it
uses the newest regular image in `iso/out/`. Both boots have networking
disabled. The live desktop and installer must start before the test calls
the wizard’s `--apply` helper. It checks for a single blank virtio disk
with a test serial and generates a temporary password inside the guest.
The offline driver warning is expected.

After a clean shutdown the same private firmware and disk boot without
the ISO. The check verifies the ext4 root, EFI partition, LTS boot entry,
automatic login, package versions and the shell’s mapped GTK, GDK and
layer-shell libraries. The test removes its private disk after QEMU exits.
It never uses either persistent VM. Exercise the wizard pages separately
with `--install`.

## Verify the GTK build on an ISO

For an image built with the fork, verify the embedded packages and shell
API version on a fresh diskless boot. This mode prefers the newest image
in `iso/out/gtk-lab/`, then checks `iso/out/`. An explicit `--iso PATH`
always wins. It restarts the live session for testing without a package CD
or package transaction.

```sh
./vm/start stillo --headless --verify-gtk
# Close the installer in the viewer before the UI tests.
./vm/start stillo
./vm/check-apps --stillo
./vm/check-motion --stillo
./vm/check-hover --stillo --native
./vm/start stillo --stop
```

Add `--x11` to the boot command to run the same checks on native Xorg.
The installer only opens on Wayland.

`./vm/check-apps --stillo` opens NetworkManager's connection editor and
Stillo Settings on an empty, unlocked live desktop. It checks the GTK
and GDK mappings and a native window on each launch, then closes the
test process. It leaves network configuration alone.

## Try a local GTK build

From a stopped VM, choose trusted archives from the GTK fork. A Stillo
desktop package built against the fork exercises the new animation API.
Set `DESKTOP_PACKAGE` to that build's `stillo-<version>-x86_64.pkg.tar.zst`.

```bash
pair=$(packaging/arch/gtk-pair ../stillo-repos/gtk3/stillo/out)
mapfile -t toolkit <<< "$pair"
./vm/start stillo --headless --gtk "${toolkit[0]}" --layer-shell "${toolkit[1]}" \
    --desktop-package "$DESKTOP_PACKAGE"
./vm/start stillo
```

The default session is Wayland. Add `--x11` to the first boot command for
native Xorg with an empty desktop. Omit `--desktop-package` to exercise the
ISO's original desktop. For older GTK-only builds, omit `--layer-shell` too.

The launcher uses genisoimage to attach packages on a second read-only CD.
It checks the live marker, overlay root and package names inside the guest,
installs them together with pacman there and starts a fresh session. It
checks the GTK files, input method cache and library mappings in the shell
and, on Wayland, the installer. The launcher rejects `--gtk` on a running VM, on
an installer disk or on an installed system. Use `./vm/start stillo --stop`
when finished. A new live boot returns to the ISO's original packages.

Run the offline launcher tests with `python3 -m unittest discover -s vm -v`.

## Check window motion

On a fresh diskless Stillo Linux guest, unlock the session and close the
installer and any other windows. With Pillow installed on the host, run
`./vm/check-motion --stillo`. The check detects native Wayland or Xorg
from the live user's shell. Keep the viewer idle while QEMU sends Super,
Escape, Super+H and the keys to restore the minimized preview.

The check counts intermediate frames with animations enabled and disabled.
It then restores the original user preference, including an unset value,
and removes the temporary captures. Use `./vm/check-motion` without the
option for the Ubuntu lab.

## Measure live panel hover

Use `--verify-gtk` on a fork image, or boot with a current `--desktop-package`
and the matching GTK and layer-shell packages. The launcher enables the
probe only on this disposable boot.
Close the installer and other windows, unlock the session and leave the
viewer idle. Run `./vm/check-hover --stillo` from the host. Repeat on a
fresh boot with `--x11` to check Xorg.

The test moves the QEMU tablet between the launcher button and empty panel
space for 3.5 seconds. For five seconds the probe requests continuous GDK
frame clock updates, leaving GTK to decide when to lay out and paint. The
extra time lets presentation feedback arrive. Only ticks from the first
to last GTK hover change count toward the results.

* The median and p95 cover GTK update, CSS validation and size allocation
  on ticks with a hover change and a layout pass. The check requires 40 such
  ticks, 40 panel paints and a p95 of at most 4 ms.
* Multiple crossings in one tick can cancel each other. The report counts
  them and shows ticks without a repaint. A tick without a draw breaks
  paint adjacency. A missing presentation timestamp breaks presentation
  adjacency. The check uses paint timing for those pairs when available.
* The default target is 60 Hz. A gap longer than 1.5 periods on the continuous
  clock, GDK presentation or fallback paint timeline fails the check. The
  number of clock ticks must also cover the elapsed time rounded to the
  nearest target period. This catches steady slowdowns even with no long
  gaps. The report shows the monitor rate separately. Run
  `./vm/check-hover --stillo --native` to enforce both rates.

GDK may estimate presentation times or supply none. Without display timing
feedback its clock can default to 60 Hz even on a faster monitor. Conversely,
a virtual compositor can send callbacks much faster than the virtual
monitor rate. The report flags rates above 1.5 times nominal. These checks
measure GTK and guest timing. Physical scanout needs a hardware test.

The test stores temporary timing and target geometry files in the live
user's runtime directory and removes them afterwards. It makes no screenshots
or recordings of user input.

## Debian and Ubuntu

The project desktop guest runs Ubuntu 24.04. A cold boot installs only the build inputs from
the seed, including Meson options and the backup guide. Use the same launcher for the two sessions.
Run `./vm/start --ssh '/usr/libexec/stillo/stillo-platform'` to see which release and backend it
detected. Native packages install those helpers in `/usr/lib/stillo`.

For a [live image built with APT](../iso/apt/README.md), pass its path explicitly with
`./vm/start stillo --check-install --iso /path/to/stillo-noble-VERSION-amd64.iso`.
Keep the matching SHA-256 and package list beside the image. This starts an isolated temporary
machine, installs offline, removes the ISO and checks the installed desktop and the APT helpers.

Use `./vm/start stillo --check-restore --iso /path/to/image.iso` to test an APT image on a
temporary Btrfs disk. It installs a small local package, checks the pre-transaction restore point,
asks the real helper to roll back, boots again and verifies the dpkg database, home files and desktop.
