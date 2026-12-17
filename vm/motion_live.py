"""Private QEMU guest-agent transport for motion and hover tests on a diskless Stillo Linux seat."""
import base64
from contextlib import contextmanager
import fcntl
import json
import time

import stillo_linux as lab


class LiveProcess:
    """QGA launches as root. The fixture and every preference change run as live."""

    def __init__(self, source, *args):
        self.result = None
        self.pid = lab.agent("guest-exec", path="/usr/bin/runuser",
                             arg=["-u", "live", "--", "/usr/bin/python3", "-c", source, *args],
                             **{"capture-output": True})["pid"]

    def poll(self):
        if self.result is None:
            status = lab.agent("guest-exec-status", pid=self.pid)
            if not status["exited"]:
                return None
            self.result = status
        return self.result.get("exitcode", 128 + self.result.get("signal", 0))

    def wait(self):
        deadline = time.monotonic() + 10
        while self.poll() is None:
            if time.monotonic() >= deadline:
                raise RuntimeError("The live guest did not finish the motion test command")
            time.sleep(.05)
        if self.poll() != 0:
            error = base64.b64decode(self.result.get("err-data", "")).decode(errors="replace")
            raise RuntimeError(error.strip() or "Guest motion test command failed")
        return base64.b64decode(self.result.get("out-data", "")).decode().strip()


SESSION_ENV = """
import os, subprocess, sys
from pathlib import Path
pid = subprocess.check_output(['pgrep', '-u', str(os.getuid()), '-xo', 'stillo-shell'], text=True).strip()
for item in Path('/proc', pid, 'environ').read_bytes().split(b'\\0'):
    name, sep, value = item.partition(b'=')
    if name in (b'DISPLAY', b'WAYLAND_DISPLAY', b'XAUTHORITY', b'XDG_RUNTIME_DIR',
                b'DBUS_SESSION_BUS_ADDRESS', b'XDG_CURRENT_DESKTOP', b'DCONF_PROFILE',
                b'XDG_SESSION_TYPE', b'XDG_CONFIG_DIRS', b'GDK_BACKEND'):
        os.environ[os.fsdecode(name)] = os.fsdecode(value)
"""

CHECK_SEAT = """
if not Path('/etc/stillo-live').exists() or subprocess.check_output(
        ['findmnt', '-no', 'FSTYPE', '/'], text=True).strip() != 'overlay':
    sys.exit('Use a diskless Stillo live session')
if 'disk' in subprocess.check_output(['lsblk', '-dnro', 'TYPE'], text=True).split():
    sys.exit('This check requires a guest without an install disk')
def running(pattern):
    return subprocess.call(['pgrep', '-u', str(os.getuid()), '-f', pattern], stdout=subprocess.DEVNULL) == 0
if running('^(/usr/bin/)?stillo-installer( |$)'):
    sys.exit('Close the Stillo installer and any other windows before measuring transitions or hover')
if running('^(/usr/bin/)?(stillo-lock|swaylock|i3lock)( |$)'):
    sys.exit('Unlock the live session before measuring transitions or hover')
session = os.environ.get('XDG_SESSION_TYPE')
if session not in ('x11', 'wayland'):
    sys.exit('No native X11 or Wayland Stillo shell found')
print(session)
"""

PREFERENCE = """
from gi.repository import Gio
settings = Gio.Settings.new('org.gnome.desktop.interface')
key = 'enable-animations'
if sys.argv[1] == 'default':
    settings.reset(key)
elif sys.argv[1] in ('true', 'false'):
    if not settings.set_boolean(key, sys.argv[1] == 'true'):
        sys.exit('Cannot set the live animation preference')
Gio.Settings.sync()
v = settings.get_user_value(key)
print(v.print_(False) if v is not None else 'default')
"""


@contextmanager
def diskless():
    if not lab.LAB.exists() or not (lab.LAB / 'boot.json').exists():
        raise RuntimeError("Boot the Stillo Linux guest with ./vm/start stillo first")
    with (lab.LAB / 'control.lock').open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if json.loads((lab.LAB / 'boot.json').read_text()).get('mode') != 'live':
            raise RuntimeError("Use ./vm/start stillo without --install or --disk")
        yield lab


def preference(session_env, value="read"):
    result = LiveProcess(session_env + PREFERENCE, value).wait()
    if result not in ("true", "false", "default") or (value != "read" and result != value):
        raise RuntimeError(f"Could not verify the live animation preference ({value})")
    return result


@contextmanager
def test_window(session_env, source):
    # QGA cannot keep a stdin pipe open like SSH. Closing a unique lease tells
    # only this fixture to quit, even if an interrupted action moved focus.
    lease = LiveProcess(session_env + """
import tempfile
print(tempfile.mkdtemp(prefix='stillo-motion-', dir=os.environ['XDG_RUNTIME_DIR']))
""").wait()
    process = None
    try:
        process = LiveProcess(source, lease)
        yield process
    finally:
        LiveProcess("from pathlib import Path; import sys; Path(sys.argv[1]).rmdir()", lease).wait()
        if process:
            process.wait()
