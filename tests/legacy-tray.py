#!/usr/bin/env python3
"""With the Stillo schema installed, run:
STILLO_TEST_DISPLAY=xvfb GDK_BACKEND=x11 xvfb-run -a dbus-run-session -- python3 tests/legacy-tray.py SHELL BRIDGE
Requires python3-gi, gir1.2-gtk-3.0 and gir1.2-ayatanaappindicator3-0.1.
"""

import ctypes
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import warnings

import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, GdkPixbuf, Gio, GLib, Gtk

warnings.filterwarnings("ignore", category=DeprecationWarning)
WATCHER = "org.kde.StatusNotifierWatcher"
ITEM = "org.kde.StatusNotifierItem"


def fixture(events):
    if events == "indicator":
        gi.require_version("AyatanaAppIndicator3", "0.1")
        from gi.repository import AyatanaAppIndicator3 as AppIndicator
        item = AppIndicator.Indicator.new("native-fixture", "utilities-terminal",
                                          AppIndicator.IndicatorCategory.APPLICATION_STATUS)
        menu = Gtk.Menu()
        menu.append(Gtk.MenuItem(label="Native action"))
        menu.show_all()
        item.set_menu(menu)
        item.set_status(AppIndicator.IndicatorStatus.ACTIVE)
    else:
        def record(action):
            with open(events, "a") as log:
                print(action, file=log)
        icon = Gtk.StatusIcon()
        icon.set_title("Stillo legacy fixture")

        def paint(color):
            pixbuf = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, True, 8, 18, 18)
            pixbuf.fill(color)
            icon.set_from_pixbuf(pixbuf)
            return True

        menu = Gtk.Menu()
        action = Gtk.MenuItem(label="Legacy action")
        menu.append(action)
        action.connect("activate", lambda *_: record("menu-action"))
        menu.show_all()

        def context(client, button, timestamp):
            menu.popup(None, None, Gtk.StatusIcon.position_menu, client, button, timestamp)
            record("context")
            def position():
                _, x, y = menu.get_window().get_origin()
                record(f"menu-position {x + menu.get_allocated_width() // 2} {y + menu.get_allocated_height() // 2}")
                return False
            GLib.idle_add(position)

        paint(0xf70dcfff)
        icon.connect("activate", lambda *_: record("activate"))
        icon.connect("popup-menu", context)
        icon.connect("scroll-event", lambda *_: record("scroll") or True)
        icon.connect("notify::embedded", lambda *_: record("embedded") if icon.is_embedded() else None)
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGUSR1, lambda: paint(0x50c16bff))
        icon.set_visible(True)
    Gtk.main()


def until(probe, description):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        try:
            result = probe()
            if result:
                return result
        except GLib.Error:
            pass
        time.sleep(0.05)
    raise AssertionError(description)


def test(shell, bridge, work):
    bus = Gio.bus_get_sync(Gio.BusType.SESSION)
    def prop(service, path, interface, name):
        return bus.call_sync(service, path, "org.freedesktop.DBus.Properties", "Get",
                             GLib.Variant("(ss)", (interface, name)), None,
                             Gio.DBusCallFlags.NONE, 1500, None).unpack()[0]

    def items():
        names = prop(WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisteredStatusNotifierItems")
        result = {}
        for name in names:
            service, path = name.split("/", 1)
            path = "/" + path
            result[prop(service, path, ITEM, "Id")] = (service, path)
        return result

    def color_position(rgb):
        root = Gdk.get_default_root_window()
        panel = Gdk.pixbuf_get_from_window(root, 0, 0, root.get_width(), min(root.get_height(), 40))
        target = bytes(rgb)
        pixels = panel.get_pixels()
        for y in range(panel.get_height()):
            row = pixels[y * panel.get_rowstride():(y+1) * panel.get_rowstride()]
            found = row.find(target)
            if found >= 0 and found % panel.get_n_channels() == 0:
                return (found // panel.get_n_channels() + 2, y + 2)
        return None

    # XTest is confined to the private Xvfb display created by the caller.
    x11 = ctypes.CDLL("libX11.so.6")
    xtst = ctypes.CDLL("libXtst.so.6")
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
    xtst.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
    xtst.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    display = x11.XOpenDisplay(None)

    def click(position, number):
        xtst.XTestFakeMotionEvent(display, -1, *position, 0)
        xtst.XTestFakeButtonEvent(display, number, 1, 0)
        xtst.XTestFakeButtonEvent(display, number, 0, 0)
        x11.XSync(display, False)

    events = work / "events"
    events.touch()
    (work / "stillo-tray-bridge").symlink_to(bridge)
    # Keep host GTK image loaders available while isolating the network applet.
    (work / "nm-applet").symlink_to("/bin/true")
    shell_env = dict(os.environ, XDG_CURRENT_DESKTOP="Stillo", XDG_SESSION_TYPE="x11",
                     PATH=str(work) + os.pathsep + os.environ["PATH"], GSETTINGS_BACKEND="memory", GIO_USE_VFS="local")
    children = []
    def spawn(argv, env=None):
        proc = subprocess.Popen(argv, env=env or dict(os.environ, GIO_USE_VFS="local", GSETTINGS_BACKEND="memory"))
        children.append(proc)
        return proc
    try:
        spawn([shell], shell_env)
        until(lambda: items() == {}, "shell watcher did not start or private bus already has tray items")
        spawn([sys.executable, __file__, "--fixture", "indicator"])
        until(lambda: "native-fixture" in items(), "native AppIndicator did not register")
        legacy = spawn([sys.executable, __file__, "--fixture", str(events)])
        until(lambda: "embedded" in events.read_text(), "GTK refused XEmbed")
        def legacy_path():
            return next((value for key, value in items().items() if key.startswith("xembed-")), None)
        service, path = until(legacy_path, "legacy SNI item missing")
        position = until(lambda: color_position((247, 13, 207)), "original pixels missing from real panel")
        assert prop(service, path, ITEM, "Title") == "Stillo legacy fixture"
        images = prop(service, path, ITEM, "IconPixmap")
        assert images[0][:2] == (24, 24)
        pixels = bytes(images[0][2])
        assert pixels.count(bytes((255, 247, 13, 207))) == 18 * 18
        assert bytes((0, 0, 0, 0)) in pixels

        try:
            bus.call_sync(service, path, ITEM, "Activate", GLib.Variant("(ii)", position),
                          None, Gio.DBusCallFlags.NONE, 1500, None)
        except GLib.Error as error:
            assert Gio.DBusError.get_remote_error(error) == "org.freedesktop.DBus.Error.AccessDenied"
        else:
            raise AssertionError("an unrelated D-Bus client could activate this tray icon")
        click(position, 1)
        until(lambda: "activate" in events.read_text(), "physical panel click did not activate GTK")
        click(position, 4)
        until(lambda: "scroll" in events.read_text(), "panel scroll did not reach GTK")
        os.kill(legacy.pid, signal.SIGUSR1)
        position = until(lambda: color_position((80, 193, 107)), "redrawn pixels missing from panel")
        click(position, 3)
        until(lambda: "context" in events.read_text(), "physical panel right click did not open GTK menu")
        def menu_position():
            for line in events.read_text().splitlines():
                if line.startswith("menu-position "):
                    return tuple(map(int, line.split()[1:]))
        click(until(menu_position, "legacy menu was not mapped"), 1)
        until(lambda: "menu-action" in events.read_text(), "physical click did not run the legacy menu action")
        legacy.terminate()
        legacy.wait(timeout=3)
        until(lambda: set(items()) == {"native-fixture"}, "removing legacy icon disturbed native AppIndicator")
        print("PASS: native and XEmbed coexist; panel pixels, live repaint, click, scroll, context, removal")
    finally:
        for proc in reversed(children):
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=3)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--fixture"]:
        fixture(sys.argv[2])
    else:
        if len(sys.argv) != 3:
            sys.exit(__doc__)
        if not (os.environ.get("STILLO_TEST_DISPLAY") == "xvfb" and os.environ.get("DBUS_SESSION_BUS_ADDRESS")):
            sys.exit("Set STILLO_TEST_DISPLAY=xvfb and use xvfb-run -a dbus-run-session for this test")
        with tempfile.TemporaryDirectory() as temp:
            test(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(temp))
