"""Install a Stillo image and cold-boot it, entirely inside disposable KVM guests."""
from pathlib import Path
import subprocess
import tempfile
import time

import stillo_linux as lab


# No plan or login secret crosses the guest agent channel. Only the drive
# attached below has this serial. Never accept a target disk from the CLI.
INSTALL = lab.LIVE_ROOT + r"""
set -o pipefail
trap 'echo "Live system check failed at line $LINENO" >&2' ERR
test -d /sys/firmware/efi
systemd-detect-virt --vm | grep -Ex 'kvm|qemu'
test "$(lsblk -dnro NAME,TYPE | awk '$2 == "disk" {print $1}')" = vda
test "$(cat /sys/block/vda/serial)" = stillo-install
test "$(blockdev --getsize64 /dev/vda)" = 34359738368
test "$(lsblk -nro TYPE /dev/vda)" = disk
signatures=$(wipefs --no-act --noheadings --output TYPE /dev/vda)
test -z "$signatures"
if findmnt -rn -S /dev/vda; then exit 1; fi
python3 - "$1" <<'GUEST'
from pathlib import Path
import secrets
import subprocess
import sys

plan = f'''[plan]
language=en_US.UTF-8
timezone=Europe/Vienna
layout=us
variant=
mode=erase
disk=/dev/vda
confirm=vda
filesystem={sys.argv[1]}
swap=none
bootloader={'grub' if Path('/etc/stillo-base').exists() else 'systemd-boot'}
full_name=Stillo Test
username=stillotest
password={secrets.token_hex(24)}
hostname=stillo-test
encrypt=false
autologin=true
light={'true' if sys.argv[1] == 'ext4' else 'false'}
passphrase=
kernel=lts
updates=off
add=
remove=
extra=
'''
result = subprocess.run(['/usr/bin/stillo-installer', '--apply'], input=plan,
                        stdout=subprocess.PIPE, text=True)
for line in result.stdout.splitlines():
    print(line if len(line) < 400 else line[:400] + '…')
if result.returncode or not result.stdout.endswith('DONE\n'):
    sys.exit('Stillo installation failed')
GUEST
sync
"""


VERIFY = r"""
set -euE
trap 'echo "Installed system check failed at $BASH_COMMAND" >&2' ERR
test ! -e /etc/stillo-live
test "$(findmnt -no SOURCE,FSTYPE /)" = "/dev/vda2 $2"
test "$(cat /sys/block/vda/serial)" = stillo-install
if test -f /etc/stillo-base; then
    test "$(findmnt -no SOURCE /boot)" = /dev/vda4
    test "$(findmnt -no SOURCE /boot/efi)" = /dev/vda1
    test -s /boot/grub/grub.cfg
    test -s "/boot/initrd.img-$(uname -r)"
    test ! -f /etc/sudoers.d/stillo-live
    if getent passwd live; then exit 1; fi
else
    test "$(findmnt -no SOURCE /boot)" = /dev/vda1
    test -s /boot/loader/entries/stillo-linux-lts.conf
    test -s /boot/initramfs-linux-lts.img
fi
test "$(cat /proc/sys/kernel/hostname)" = stillo-test
for i in {1..90}; do
    if pid=$(pgrep -u stillotest -ox stillo-shell); then break; fi
    sleep 1
done
test -n "$pid" || { echo "No installed desktop session" >&2; exit 1; }
if test -f /etc/stillo-base; then
    test "$(/usr/lib/stillo/stillo-platform packages)" = apt
    test -z "$(dpkg --audit)"
    if grep -Eq '^(noble|resolute)$' /etc/stillo-base; then
        mode=dark
        if [ "$2" = ext4 ]; then mode=light; fi
        grep -qx "appearance=$mode" /etc/stillo/greeter.conf
        test -s /usr/share/backgrounds/warty-final-ubuntu.png
        test -s /usr/share/backgrounds/ubuntu-wallpaper-d.png
        grep -q 'Stillo on Ubuntu' /usr/share/icons/hicolor/scalable/apps/stillo.svg
        export XDG_CURRENT_DESKTOP=Stillo GSETTINGS_BACKEND=memory
        test "$(gsettings get org.gnome.desktop.interface color-scheme)" = "'prefer-$mode'"
        test "$(gsettings get org.gnome.desktop.interface gtk-theme)" = "'Stillo-Ubuntu-${mode^}'"
        echo "PASS Ubuntu $mode appearance"
        unset XDG_CURRENT_DESKTOP GSETTINGS_BACKEND
    fi
    while read -r name version; do
        test "$(dpkg-query -W -f='${Version}' "$name")" = "$version"
    done <<< "$1"
    /usr/lib/stillo/stillo-updates status | grep -Fx backend=apt
    /usr/lib/stillo/stillo-drivers status | grep -E '^backend=(ubuntu|debian)$'
    /usr/lib/stillo/stillo-backup-helper status
    findmnt -no SOURCE,FSTYPE /boot
    exit 0
fi
# The live image leaves out sync databases. Query only the local installation.
query=(pacman --config /dev/null)
"${query[@]}" -Q stillo stillo-desktop linux-lts
while read -r name version; do
    test "$("${query[@]}" -Q "$name")" = "$name $version"
done <<< "$1"
if "${query[@]}" -Q stillo-gtk3 >/dev/null 2>&1; then
    "${query[@]}" -Qk stillo-gtk3 stillo-gtk-layer-shell
    readelf --version-info /usr/bin/stillo-shell | grep -qw STILLO_GTK_1
fi
for lib in libgtk-3.so.0 libgdk-3.so.0 libgtk-layer-shell.so.0; do
    so=$(readlink -e "/usr/lib/$lib")
    awk -v file="$so" '$6 == file && NF == 6 {seen=1} END {exit !seen}' "/proc/$pid/maps"
    printf 'Installed shell loaded %s\n' "$so"
done
findmnt -no SOURCE,FSTYPE /
findmnt -no SOURCE,FSTYPE /boot
"""


# Only used on the freshly installed offline test disk after the desktop boot check.
TRANSACTION = r"""
set -eu
test "$(cat /sys/block/vda/serial)" = stillo-install
test "$(findmnt -no FSTYPE /)" = btrfs
test ! -e /etc/stillo-rollback-check
mkdir -p /tmp/probe/DEBIAN /tmp/probe/etc
cat >/tmp/probe/DEBIAN/control <<EOF
Package: stillo-rollback-check
Version: 1
Architecture: all
Maintainer: Stillo <test@example.invalid>
Description: Offline restore check
EOF
echo installed >/tmp/probe/etc/stillo-rollback-check
dpkg-deb --build /tmp/probe /tmp/probe.deb
apt-get -o Dpkg::Use-Pty=0 -y install /tmp/probe.deb
test -s /etc/stillo-rollback-check
id=$(cat /var/lib/stillo-backup/last)
point=/.snapshots/stillo/$id
test "$(cat "$point/backend")" = apt
grep '^stillo-desktop ' "$point/packages.txt"
test -s "$point/boot/grub/grub.cfg"
test ! -e "$point/snapshot/etc/stillo-rollback-check"
echo preserved >/home/stillotest/rollback-check
/usr/lib/stillo/stillo-backup-helper rollback "$id"
sync
"""

RESTORED = r"""
set -eu
test -s /var/lib/stillo-backup/restored
test ! -e /etc/stillo-rollback-check
if dpkg-query -W stillo-rollback-check 2>/dev/null; then exit 1; fi
test "$(cat /home/stillotest/rollback-check)" = preserved
echo "Restored system and dpkg database. Home data preserved."
"""


def expected_packages(iso):
    packages = Path(str(iso) + ".packages")
    if not packages.is_file() or not Path(str(iso) + ".sha256").is_file():
        raise RuntimeError("The install check requires the ISO's .packages and .sha256 files")
    versions = {}
    for line in packages.read_text().splitlines():
        fields = line.split()
        if len(fields) != 2 or fields[0] in versions:
            raise RuntimeError("Invalid ISO package manifest")
        versions[fields[0]] = fields[1]
    if "stillo-wlroots" in versions:
        required = ["stillo", "stillo-desktop", "stillo-wlroots", "stillo-updates", "stillo-drivers",
                    "stillo-backup", "stillo-greeter", "stillo-installer"]
        if "linux-lts" in versions or any(name not in versions for name in required):
            raise RuntimeError("Invalid APT desktop manifest")
        if len({versions[name] for name in required}) != 1:
            raise RuntimeError("Mixed Stillo builds in the APT image")
        return "\n".join(f"{name} {versions[name]}" for name in required)
    required = ["stillo", "stillo-desktop", "linux-lts"]
    fork = ["stillo-gtk3", "stillo-gtk-layer-shell"]
    stock = ["gtk3", "gtk-layer-shell"]
    has_fork = any(name in versions for name in fork)
    if has_fork and any(name in versions for name in stock):
        raise RuntimeError("The ISO manifest mixes stock and Stillo GTK packages")
    required.extend(fork if has_fork else stock)
    for name in required:
        if name not in versions:
            raise RuntimeError(f"Missing {name} in the ISO manifest")
    return "\n".join(f"{name} {versions[name]}" for name in required)


def boot_check(directory, disk, iso, qmp, expected, *, restore=False, after=False):
    fs = "btrfs" if restore else "ext4"
    cmd = lab.machine(directory, directory / "vars.fd", iso, offline=True)
    cmd += lab.drive(disk, "if=none,id=target,format=qcow2,discard=unmap")
    cmd += ["-device", "virtio-blk-pci,drive=target,serial=stillo-install"]
    channel = directory / "agent.sock"
    with subprocess.Popen(cmd) as vm:
        try:
            if iso:
                lab.desktop(channel=channel)
                print("Live desktop ready. Installing offline on the blank temporary disk.", flush=True)
                if lab.execute(["/usr/bin/bash", "-ec", INSTALL, "install", fs], timeout=1200, channel=channel):
                    raise RuntimeError("The installer or its blank-disk checks failed")
            else:
                print("Booting the installed system without the ISO.", flush=True)
                deadline = time.monotonic() + 180
                while time.monotonic() < deadline and vm.poll() is None:
                    try:
                        lab.agent("guest-ping", channel=channel)
                        break
                    except (ConnectionError, FileNotFoundError, TimeoutError):
                        time.sleep(2)
                else:
                    raise RuntimeError("Installed guest agent did not start")
                if lab.execute(["/usr/bin/bash", "-c", VERIFY, "check", expected, fs], channel=channel):
                    raise RuntimeError("Installed desktop verification failed")
                if restore:
                    check = RESTORED if after else TRANSACTION
                    if lab.execute(["/usr/bin/bash", "-c", check], timeout=300, channel=channel):
                        raise RuntimeError("Restore point verification failed")
            qmp("system_powerdown", monitor=directory / "qmp.sock")
            if vm.wait(timeout=100):
                raise RuntimeError("QEMU exited with an error")
        finally:
            # Reap only the child that owns this temporary disk before cleanup.
            if vm.poll() is None:
                vm.kill()


def run(iso, qmp, *, restore=False):
    expected = expected_packages(iso)
    if restore and "stillo-wlroots " not in expected:
        raise RuntimeError("The APT rollback check requires an APT image")
    with tempfile.TemporaryDirectory(prefix="stillo-install-") as tmp:
        directory = Path(tmp)
        disk = directory / "blank.qcow2"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", disk, "32G"], check=True)
        for medium in (iso, None):
            boot_check(directory, disk, medium, qmp, expected, restore=restore)
        if restore:
            boot_check(directory, disk, None, qmp, expected, restore=True, after=True)
    print("PASS offline Stillo installation and disk-only desktop boot")
