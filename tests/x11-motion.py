#!/usr/bin/env python3
"""Run python3 tests/x11-motion.py /path/to/stillo-core.

Requires python3-xlib, Xvfb, xauth, dbus-run-session and gsettings. With
xcompmgr on PATH this also checks the ordinary-window appearance transition.
All clients, settings and screens live in a temporary private X11 session.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from Xlib import X, XK, display, error
from Xlib.protocol import event
from Xlib.ext import xtest


def wait_for(check, seconds=3):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.005)
    raise AssertionError(f"Timed out waiting for {check.__name__}")


def run_private(core):
    x = display.Display()
    root = x.screen().root
    atom = x.intern_atom
    red, green = 0xEF2255, 0x22DD77

    def prop(window, key):
        p = window.get_full_property(atom(key), X.AnyPropertyType)
        return list(p.value) if p else []

    def make_window(x_pos, y_pos, width, height, color):
        return root.create_window(x_pos, y_pos, width, height, 0, X.CopyFromParent,
                                  X.InputOutput, X.CopyFromParent, background_pixel=color)

    first = make_window(20, 20, 100, 100, 0x112233)
    app = make_window(63, 92, 340, 220, red)
    first.map()
    app.map()
    x.sync()
    core_process = subprocess.Popen([core, "--backend", "x11"])
    try:
        wait_for(lambda: prop(root, "_NET_ACTIVE_WINDOW") == [app.id])
        gc = app.create_gc(foreground=green)

        def paint():
            app.fill_rectangle(gc, 170, 0, 170, 220)
            x.sync()

        def request(name, value):
            message = event.ClientMessage(window=app, client_type=atom(name),
                                          data=(32, [value, X.CurrentTime, 0, 0, 0]))
            root.send_event(message, event_mask=X.SubstructureRedirectMask | X.SubstructureNotifyMask)
            x.flush()

        def press_minimize():
            for kind, keysym in [(X.KeyPress, "Super_L"), (X.KeyPress, "h"),
                                  (X.KeyRelease, "h"), (X.KeyRelease, "Super_L")]:
                xtest.fake_input(x, kind, x.keysym_to_keycode(XK.string_to_keysym(keysym)))
            x.flush()

        def pixel(drawable, x_pos, y_pos):
            return int.from_bytes(drawable.get_image(x_pos, y_pos, 1, 1, X.ZPixmap, 0xFFFFFFFF).data,
                                  sys.byteorder) & 0xFFFFFF

        def overlays():
            for child in root.query_tree().children:
                try:
                    attr = child.get_attributes()
                    if attr.override_redirect and attr.map_state == X.IsViewable and attr.win_class == X.InputOutput:
                        yield child
                except error.BadWindow:
                    pass

        def frames():
            end = time.monotonic() + .3
            widths = []
            while time.monotonic() < end:
                for overlay in overlays():
                    try:
                        g = overlay.get_geometry()
                    except error.BadWindow:
                        continue
                    if 55 < g.width < 338:
                        a = pixel(root, g.x + g.width // 4, g.y + g.height // 2)
                        b = pixel(root, g.x + 3 * g.width // 4, g.y + g.height // 2)
                        if (a, b) == (red, green) and g.width not in widths:
                            widths.append(g.width)
                time.sleep(.007)
            return widths

        def hidden():
            return app.get_attributes().map_state == X.IsUnmapped and prop(app, "WM_STATE")[:1] == [3]

        def normal():
            return app.get_attributes().map_state == X.IsViewable and prop(app, "WM_STATE")[:1] == [1]

        paint()
        request("WM_CHANGE_STATE", 3)
        shrinking = frames()
        assert len(shrinking) >= 3 and shrinking == sorted(shrinking, reverse=True), shrinking
        assert hidden() and atom("_NET_WM_STATE_HIDDEN") in prop(app, "_NET_WM_STATE")
        assert app.id in prop(root, "_NET_CLIENT_LIST") and prop(root, "_NET_ACTIVE_WINDOW") == [first.id]
        thumb = x.create_resource_object("pixmap", prop(app, "_STILLO_MINIMIZED_PREVIEW")[0])
        assert pixel(thumb, 274, 100) == green
        request("_NET_ACTIVE_WINDOW", 2)
        growing = frames()
        assert len(growing) >= 3 and growing == sorted(growing), growing
        assert normal() and prop(root, "_NET_ACTIVE_WINDOW") == [app.id]
        assert not prop(app, "_STILLO_MINIMIZED_PREVIEW")
        print(f"Minimize and restore retained real client pixels at widths {shrinking} and {growing}.")

        if x.get_selection_owner(atom("_NET_WM_CM_S0")):
            background = pixel(root, 480, 125)
            foreground = 0xFFEE11 if background != 0xFFEE11 else 0x1122EF
            new_app = make_window(445, 100, 150, 100, foreground)
            new_app.map()
            x.flush()
            values, pixels = [], set()
            end = time.monotonic() + .25
            while time.monotonic() < end:
                pixels.add(pixel(root, 480, 125))
                opacity = prop(new_app, "_NET_WM_WINDOW_OPACITY")
                if opacity and opacity[0] not in values:
                    values.append(opacity[0])
                time.sleep(.005)
            assert len(values) >= 3 and values == sorted(values), values
            assert not prop(new_app, "_NET_WM_WINDOW_OPACITY")
            intermediate = pixels - {background, foreground}
            assert len(intermediate) >= 3, pixels
            print(f"New window used {len(values)} opacity levels and {len(intermediate)} intermediate pixel colors.")
            new_app.destroy()
            x.sync()
            wait_for(lambda: prop(root, "_NET_ACTIVE_WINDOW") == [app.id])

        subprocess.run(["gsettings", "set", "org.gnome.desktop.interface", "enable-animations", "false"], check=True)
        time.sleep(.15)
        paint()
        press_minimize()
        wait_for(hidden)
        assert not list(overlays())
        app.map()
        x.flush()
        wait_for(normal)
        assert not list(overlays()) and prop(root, "_NET_ACTIVE_WINDOW") == [app.id]
        subprocess.run(["gsettings", "set", "org.gnome.desktop.interface", "enable-animations", "true"], check=True)
        time.sleep(.15)
        # A locker uses a raised override-redirect window. An application can
        # still send the WM protocol messages while the locker owns the input.
        cover_color = 0x13578A
        cover = root.create_window(0, 0, 900, 600, 0, X.CopyFromParent, X.InputOutput,
                                   X.CopyFromParent, override_redirect=True, background_pixel=cover_color)
        cover.map()
        x.sync()
        wait_for(lambda: pixel(root, 180, 155) == cover_color)
        for name, value in [("WM_CHANGE_STATE", 3), ("_NET_ACTIVE_WINDOW", 2)]:
            request(name, value)
            end = time.monotonic() + .26
            while time.monotonic() < end:
                assert pixel(root, 180, 155) == cover_color
                time.sleep(.007)
        cover.destroy()
        x.sync()
        assert normal()
        print("A raised lock-screen surrogate stayed above minimized and restored app content.")
        paint()
        press_minimize()
        wait_for(lambda: list(overlays()))
        app.destroy()
        x.flush()
        wait_for(lambda: app.id not in prop(root, "_NET_CLIENT_LIST") and not list(overlays()))
        print("Live reduced motion, Super+H, remapping and mid-transition destruction passed.")
    finally:
        core_process.terminate()
        core_process.wait(timeout=4)
        x.close()


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--private":
        run_private(sys.argv[2])
        return
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    core = str(Path(sys.argv[1]).resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="stillo-x11-motion-") as directory:
        folder = Path(directory)
        for sub in ("config", "cache", "data", "runtime", "state", "bin"):
            (folder / sub).mkdir(mode=0o700)
        shell = folder / "bin/stillo-shell"
        shell.write_text("#!/bin/sh\nexit 0\n")
        shell.chmod(0o700)
        env = dict(PATH=str(folder / "bin") + ":" + os.environ["PATH"], HOME=directory,
                   XDG_CONFIG_HOME=str(folder / "config"), XDG_CACHE_HOME=str(folder / "cache"),
                   XDG_DATA_HOME=str(folder / "data"), XDG_STATE_HOME=str(folder / "state"),
                   XDG_RUNTIME_DIR=str(folder / "runtime"), GSETTINGS_BACKEND="keyfile", GIO_USE_VFS="local",
                   DBUS_SYSTEM_BUS_ADDRESS="unix:path=" + str(folder / "no-system-bus"))
        subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 900x600x24 -nolisten tcp",
                        "dbus-run-session", "--", sys.executable, __file__, "--private", core],
                       env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
