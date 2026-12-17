# Debian and Ubuntu packages

Build one amd64 package set per release from a complete Stillo source tree. With split repositories, use
`stillo-linux/tools/assemble-tree` first. The desktop, apps, installer and helpers share the same sources
as the pacman packages.

| Base | Suite | Drivers |
| --- | --- | --- |
| Ubuntu 26.04 LTS | resolute | ubuntu-drivers-common |
| Ubuntu 24.04 LTS | noble | ubuntu-drivers-common |
| Debian 13 | trixie | Debian firmware and optional nvidia-detect |

## Ubuntu appearance

The native Ubuntu builds use the release artwork from `ubuntu-wallpapers`, Yaru icons, Ubuntu Sans
and the orange Stillo mark. The installer follows the live session. Light and Dark update the live
desktop and set the starting appearance of the new Stillo session and greeter. A preview launched
on an existing system changes only its own window. Users can change the desktop mode in Appearance
and keep custom pictures per display. Debian and Arch retain the original Stillo palette and artwork.

Meson reads the base from `stillo-platform` for native APT builds. Set `-Dubuntu_theme=enabled`
or `-Dubuntu_theme=disabled` to select the target explicitly when cross-compiling.

## Build

In a disposable Ubuntu amd64 VM, install `debootstrap ubuntu-keyring debian-archive-keyring` and run
the following from the source root. Allow space for one build root per release. Each root persists in
`/var/tmp/stillo-SUITE` to speed up rebuilds. The script mounts the VM's devices and proc filesystem and
installs build dependencies inside the selected root. Use a trusted checkout and a dedicated VM.

```sh
sudo packaging/debian/build-root resolute
sudo packaging/debian/build-root noble
sudo packaging/debian/build-root trixie
```

The builder checks the suite, installs native build dependencies, builds the pinned compositor stack with
`vm/guest/wlroots`, then runs `dpkg-buildpackage` as an unprivileged user. The desktop binary uses a private
library path under `/opt/wlroots-0.20`. Its package carries the library notices. Keep the verified source
archive cache for license extraction. On an already provisioned native builder, `packaging/debian/build`
does just the last step. Output goes to `packaging/debian/out/SUITE/`. Builds have timestamped versions
and a suite suffix. Keep one coherent build of all 14 binary packages per release.

## Verify

1. Run `python3 -I tests/distributions.py` for platform, driver, APT policy, transaction and installer fixtures.
2. In a disposable native VM run `python3 -I packaging/debian/test-status.py` and
   `sudo packaging/debian/test-hooks`. The latter installs and removes a tiny fixture and records the
   actual APT callbacks. It does not roll back a machine.
3. On a clean target, run `apt-get -s install ./stillo*.deb` with that release's 14 packages. Check the
   dependency plan before installing. The `stillo-desktop` metapackage brings the apps and system tools.
   The greeter and image installer are separate. Choose Stillo in the existing display manager.
4. In the private repository tools run `packaging/repo/apt/test noble /path/to/out/noble`, substituting
   each suite. This checks a local signed index and a real download with temporary keys, then checks
   that tampering fails. Never reuse a test key for releases.
5. Check native Xorg and Wayland, a reboot after updating, a real pre-upgrade snapshot and rollback,
   NVIDIA/DKMS and Secure Boot on hardware, and an offline install from the image before advertising a release.

The public base URL is `https://stillo.org/repo/apt/`. Clients use a per-source Signed-By keyring.
The website enables the setup instructions per suite only once a release has passed qualification.

See the [local qualification record](VERIFICATION.md) for the checks completed so far.
