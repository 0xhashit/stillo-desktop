"""Boot Stillo Linux in KVM. The default live session has no writable disk."""
import argparse
import base64
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
LAB = ROOT / ".vm/stillo-linux"
MONITOR = LAB / "qmp.sock"
AGENT = LAB / "agent.sock"
SPICE = LAB / "display.sock"
DISK = LAB / "stillo.qcow2"
FIRMWARE = Path("/usr/share/edk2/x64")


def live_image(path, *, verify_gtk=False):
    if path is None:
        out = ROOT / "iso/out"
        if verify_gtk:
            path = max((out / "gtk-lab").glob("stillo-*-x86_64.iso"), default=None)
        if path is None:
            path = max(out.glob("stillo-*-x86_64.iso"), default=None)
        if path is None:
            raise RuntimeError("No Stillo ISO in iso/out. Build it with iso/build or pass --iso PATH.")
    path = path.resolve(strict=True)
    if not path.is_file():
        raise RuntimeError(f"Expected a Stillo ISO file at {path}")
    checksum = Path(str(path) + ".sha256")
    if checksum.exists():
        fields = checksum.read_text().split()
        with path.open("rb") as stream:
            if not fields or hashlib.file_digest(stream, "sha256").hexdigest() != fields[0]:
                raise RuntimeError(f"Checksum mismatch for {path.name}")
    else:
        print(f"No SHA-256 file beside {path.name}", file=sys.stderr)
    return path


def drive(path, options):
    # QEMU doubles commas inside option values.
    return ["-drive", f"file={str(path).replace(',', ',,')},{options}"]


def machine(directory, nvram, iso, *, offline=False):
    """Common UEFI machine, with all writable state under the selected directory."""
    if not nvram.exists():
        shutil.copyfile(FIRMWARE / "OVMF_VARS.4m.fd", nvram)
    cmd = ["qemu-system-x86_64", "-name", "Stillo Linux Lab", "-machine", "q35,accel=kvm",
           "-cpu", "host", "-smp", "4", "-m", "6144", "-display", "none",
           "-vga", "none", "-device", "virtio-vga", "-device", "qemu-xhci", "-device", "usb-tablet",
           "-device", "virtio-rng-pci", "-nic", "none" if offline else "user,model=virtio-net-pci",
           "-spice", f"unix=on,addr={directory / 'display.sock'},disable-ticketing=on,disable-copy-paste=on",
           "-device", "virtio-serial", "-chardev", "spicevmc,id=spice,name=vdagent",
           "-device", "virtserialport,chardev=spice,name=com.redhat.spice.0",
           "-chardev", f"socket,id=ga,path={directory / 'agent.sock'},server=on,wait=off",
           "-device", "virtserialport,chardev=ga,name=org.qemu.guest_agent.0",
           "-qmp", f"unix:{directory / 'qmp.sock'},server=on,wait=off", "-serial", f"file:{directory}/serial.log",
           "-D", str(directory / "qemu.log")]
    cmd += drive(FIRMWARE / "OVMF_CODE.4m.fd", "if=pflash,format=raw,readonly=on")
    cmd += drive(nvram, "if=pflash,format=raw")
    if iso:
        cmd += drive(iso, "format=raw,media=cdrom,readonly=on")
        cmd += ["-boot", "once=d"]
    return cmd


def boot(args):
    iso = None if args.disk else live_image(args.iso, verify_gtk=args.verify_gtk)
    if args.disk and not DISK.is_file():
        raise RuntimeError("No installed disk. Boot with --install and run the installer first.")
    # Keep live-only firmware state separate from the installed disk's boot entries.
    nvram = LAB / ("installed.fd" if args.install or args.disk else "live.fd")
    cmd = machine(LAB, nvram, iso) + ["-daemonize"]
    if args.install or args.disk:
        if not DISK.exists():
            subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", DISK, "32G"], check=True)
        cmd += drive(DISK, "if=virtio,format=qcow2,discard=unmap")
    if args.gtk:
        packages = []
        for name, source in (("candidate", args.gtk), ("layer", args.layer_shell),
                             ("desktop", args.desktop_package)):
            if source is None:
                continue
            package = source.resolve(strict=True)
            if not package.is_file() or not package.name.endswith(".pkg.tar.zst"):
                raise RuntimeError(f"Expected a .pkg.tar.zst package file at {package}")
            packages.append(f"{name}.pkg.tar.zst={package}")
        subprocess.run(["genisoimage", "-quiet", "-R", "-V", "STILLO_TEST",
                        "-o", LAB / "test.iso", "-graft-points", *packages], check=True)
        cmd += drive(LAB / "test.iso", "format=raw,media=cdrom,readonly=on")
    subprocess.run(cmd, check=True)
    (LAB / "boot.json").write_text(json.dumps({
        "mode": "installed" if args.disk else "installer" if args.install else "live",
        "iso": iso.name if iso else None,
        "session": "x11" if args.x11 else "wayland" if iso else None,
    }))


def agent(command, *, channel=None, **arguments):
    # No guest login credentials or network ports. Ignore a late reply from
    # a previous connection while the guest agent was starting up.
    request = {"execute": command, "arguments": arguments, "id": time.monotonic_ns()}
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(4)
        sock.connect(str(channel or AGENT))
        sock.sendall(json.dumps(request).encode() + b"\n")
        with sock.makefile("rb") as stream:
            for line in stream:
                reply = json.loads(line)
                if reply.get("id") != request["id"]:
                    continue
                if "error" in reply:
                    raise RuntimeError(str(reply["error"]))
                return reply["return"]
    raise RuntimeError("Stillo Linux guest agent disconnected")


def execute(argv, timeout=120, *, channel=None):
    pid = agent("guest-exec", channel=channel, path=argv[0], arg=argv[1:], **{"capture-output": True})["pid"]
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status = agent("guest-exec-status", channel=channel, pid=pid)
        if status["exited"]:
            for key, stream in (("out", sys.stdout), ("err", sys.stderr)):
                stream.buffer.write(base64.b64decode(status.get(key + "-data", "")))
                stream.flush()
                if status.get(key + "-truncated"):
                    print(f"Guest std{key} truncated", file=sys.stderr)
            return status.get("exitcode", 128 + status.get("signal", 0))
        time.sleep(0.15)
    raise RuntimeError(f"Guest command timed out: {argv[0]}")


def desktop(x11=False, *, channel=None):
    session = ("pgrep -x Xorg >/dev/null" if x11 else
               "pgrep -u live -f '^(/usr/bin/)?stillo-installer( |$)' >/dev/null")
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        try:
            if execute(["/usr/bin/bash", "-c",
                        "test -e /etc/stillo-live && pgrep -u live -x stillo-shell >/dev/null "
                        "&& " + session], channel=channel) == 0:
                return
        except (ConnectionError, TimeoutError, FileNotFoundError):
            pass
        time.sleep(2)
    raise RuntimeError("Timed out waiting for the live desktop. Check --capture or --exec journalctl -b.")


# This can only run on a new, diskless boot. The writable root overlay
# disappears at shutdown. Reopening an existing viewer never changes packages.
LIVE_ROOT = """
set -eu
test -e /etc/stillo-live
test "$(findmnt -no FSTYPE /)" = overlay
"""

INSTALL_PACKAGES = """
mkdir -p /run/stillo-test
mount -o ro,nosuid,nodev,noexec /dev/disk/by-label/STILLO_TEST /run/stillo-test
pkg=/run/stillo-test/candidate.pkg.tar.zst
test "$(pacman -Qqp "$pkg")" = stillo-gtk3
packages=("$pkg")
layer=/run/stillo-test/layer.pkg.tar.zst
if [[ -f $layer ]]; then
    test "$(pacman -Qqp "$layer")" = stillo-gtk-layer-shell
    packages+=("$layer")
fi
desktop=/run/stillo-test/desktop.pkg.tar.zst
if [[ -f $desktop ]]; then
    test "$(pacman -Qqp "$desktop")" = stillo
    packages+=("$desktop")
fi
pacman -U --noconfirm --ask 4 "${packages[@]}"
pacman -Q stillo-gtk3
if [[ -f $desktop ]]; then
    pacman -Q stillo
    touch /run/stillo-hover-test
fi
"""

CHECK_IMAGE = """
pacman -Q stillo stillo-gtk3 stillo-gtk-layer-shell
readelf --version-info /usr/bin/stillo-shell | grep -qw STILLO_GTK_1
touch /run/stillo-hover-test
"""

RESTART_SESSION = """
# greetd runs the initial session only once. Let the old user manager and
# Wayland socket go away before the live installer looks for a compositor.
uid=$(id -u live)
systemctl stop greetd
loginctl terminate-user live || true
for i in {1..100}; do
    test -d "/run/user/$uid" || break
    sleep 0.1
done
test ! -d "/run/user/$uid"
mv /run/greetd.run /run/stillo-test-greetd.previous
if [[ $0 == x11 ]]; then
    # Only the live overlay is writable. Start Xorg directly on greetd's VT.
    cat > /run/stillo-live-x11 <<'X11'
#!/bin/bash
export XDG_CURRENT_DESKTOP=Stillo XDG_SESSION_DESKTOP=Stillo XDG_SESSION_TYPE=x11
export DBUS_SESSION_BUS_ADDRESS="unix:path=$XDG_RUNTIME_DIR/bus"
exec startx /usr/bin/stillo-core --backend x11 -- :0 vt1 -keeptty -nolisten tcp
X11
    chmod 755 /run/stillo-live-x11
    sed -i 's|/usr/local/bin/stillo-live-session|/run/stillo-live-x11|' /etc/greetd/config.toml
fi
systemctl start greetd
"""

TEST_GTK = LIVE_ROOT + INSTALL_PACKAGES + RESTART_SESSION
TEST_IMAGE = LIVE_ROOT + CHECK_IMAGE + RESTART_SESSION

VERIFY_GTK = r"""
set -eu
pacman -Qk stillo-gtk3
test -s /usr/lib/gtk-3.0/3.0.0/immodules.cache
if [[ ${1:-} == image || -f /run/stillo-test/layer.pkg.tar.zst ]]; then
    pacman -Qk stillo-gtk-layer-shell
    shell=$(pgrep -u live -ox stillo-shell)
    so=$(readlink -e /usr/lib/libgtk-layer-shell.so.0)
    awk -v file="$so" '$6 == file && NF == 6 { seen=1 } END { exit !seen }' "/proc/$shell/maps"
    printf 'stillo-shell loaded %s\n' "$so"
fi
apps=(stillo-shell)
if [[ $0 == wayland ]]; then apps+=(stillo-installer); fi
for app in "${apps[@]}"; do
    pid=$(pgrep -u live -of "^(/usr/bin/)?$app( |$)")
    for lib in gtk gdk; do
        so=$(readlink -e "/usr/lib/lib$lib-3.so.0")
        awk -v file="$so" '$6 == file && NF == 6 { seen=1 } END { exit !seen }' "/proc/$pid/maps"
        printf '%s loaded %s\n' "$app" "$so"
    done
done
"""


def main(argv, qmp, running, viewer_cmd):
    p = argparse.ArgumentParser(prog="./vm/start stillo", description=__doc__)
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--check-install", action="store_true",
                      help="install offline on a new temporary disk and boot it without the ISO")
    mode.add_argument("--check-restore", action="store_true",
                      help="install an APT image on temporary Btrfs, then test a package change and rollback")
    mode.add_argument("--install", action="store_true", help="attach the lab's persistent 32 GiB install disk")
    mode.add_argument("--disk", action="store_true", help="boot that disk without an ISO")
    mode.add_argument("--gtk", type=Path, metavar="PACKAGE", help="test a local stillo-gtk3 package on a fresh live boot")
    mode.add_argument("--verify-gtk", action="store_true",
                      help="verify the fork built into a live ISO, preferring iso/out/gtk-lab")
    p.add_argument("--layer-shell", type=Path, metavar="PACKAGE", help="also test the matched stillo-gtk-layer-shell package")
    p.add_argument("--desktop-package", type=Path, metavar="PACKAGE", help="also test a local stillo desktop package")
    p.add_argument("--x11", action="store_true", help="run a GTK test on native Xorg instead of Wayland")
    p.add_argument("--iso", type=Path, help="override the newest Stillo Linux ISO in iso/out")
    action = p.add_mutually_exclusive_group()
    action.add_argument("--status", action="store_true")
    action.add_argument("--headless", action="store_true", help="skip the SPICE viewer")
    action.add_argument("--capture", action="store_true", help="save a PNG under .vm/stillo-linux")
    action.add_argument("--stop", action="store_true", help="request a clean guest shutdown")
    action.add_argument("--exec", dest="command", nargs=argparse.REMAINDER, help="run a command as guest root via QEMU guest agent")
    args = p.parse_args(argv)
    if args.disk and args.iso:
        p.error("--disk boots without an ISO")
    if args.layer_shell and not args.gtk:
        p.error("--layer-shell requires --gtk")
    if args.desktop_package and not args.layer_shell:
        p.error("--desktop-package requires --gtk and --layer-shell")
    test_gtk = args.gtk is not None or args.verify_gtk
    if args.x11 and not test_gtk:
        p.error("--x11 requires a fresh --gtk or --verify-gtk live test")
    options = test_gtk or args.iso or args.disk or args.install or args.check_install or args.check_restore
    if options and (args.status or args.capture or args.stop or args.command is not None):
        p.error("Boot options cannot be combined with a command on a running VM")
    if args.command == []:
        p.error("--exec needs a guest command")
    os.umask(0o077)
    if args.check_install or args.check_restore:
        import install_check
        return install_check.run(live_image(args.iso), qmp, restore=args.check_restore)
    LAB.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (LAB / "control.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        active = running(monitor=MONITOR)
        if args.status:
            state = {"status": "stopped"}
            if active:
                state = json.loads((LAB / "boot.json").read_text())
                state["status"] = qmp("query-status", monitor=MONITOR)["status"]
                state["kvm"] = qmp("query-kvm", monitor=MONITOR)["enabled"]
            print(json.dumps(state))
            return
        if args.stop:
            if not active:
                return
            qmp("system_powerdown", monitor=MONITOR)
            for _ in range(90):
                if not running(monitor=MONITOR):
                    return
                time.sleep(1)
            raise RuntimeError("Guest has not shut down. Check its viewer.")
        if args.capture or args.command:
            if not active:
                raise RuntimeError("Start the Stillo Linux lab first with ./vm/start stillo")
            if args.command:
                raise SystemExit(execute(args.command))
            path = LAB / f"capture-{time.time_ns()}.png"
            qmp("screendump", {"filename": str(path), "format": "png"}, monitor=MONITOR)
            print(path)
            return
        if active and options:
            p.error("Save guest work and use ./vm/start stillo --stop before changing boot options.")
        viewer = None if args.headless else viewer_cmd(SPICE)
        if not active:
            boot(args)
        if not active and not args.disk and (args.headless or test_gtk):
            desktop()
            if test_gtk:
                session = "x11" if args.x11 else "wayland"
                setup = TEST_IMAGE if args.verify_gtk else TEST_GTK
                if execute(["/usr/bin/bash", "-c", setup, session]):
                    if args.verify_gtk:
                        raise RuntimeError("The live image needs a matching Stillo GTK and desktop build")
                    raise RuntimeError("Stillo GTK test package failed to install in the live VM")
                desktop(args.x11)
                verify = ["/usr/bin/bash", "-c", VERIFY_GTK, session]
                if args.verify_gtk:
                    verify.append("image")
                if execute(verify):
                    raise RuntimeError("Stillo GTK package or live desktop library check failed")
            print("Stillo Linux live desktop is ready.")
    if viewer:
        os.execvp(viewer[0], viewer)
