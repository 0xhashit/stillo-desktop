#!/usr/bin/env python3
"""Keep Awake: an example Stillo plugin that uses every optional v1 capability.

- Quick settings: a "Keep awake" switch in the top bar's plugin menu.
- Search: type "awake", "sleep" or "caffeine" in the app library.
- Shortcuts: Super+Shift+A switches it (see [Shortcut toggle] in the manifest).

While on, it holds a logind sleep inhibitor (and an idle one, so the screen stays on, unless that setting
is off) through systemd-inhibit. It reads its two settings straight from the key file Settings writes, the
path in STILLO_PLUGIN_SETTINGS, without the helper library: see setting() below.
Uses only Python 3 and PyGObject (Gio, GLib)."""
import os
import signal
import subprocess

from gi.repository import Gio, GLib

PLUGIN_ID = os.environ.get("STILLO_PLUGIN_ID", "org.stillo.example-keep-awake")
NODE = """<node>
  <interface name="org.stillo.SearchProvider1">
    <method name="GetResults"><arg type="as" direction="in"/><arg type="a(ssss)" direction="out"/></method>
    <method name="Activate"><arg type="s" direction="in"/><arg type="as" direction="in"/>
      <arg type="u" direction="in"/></method>
  </interface>
  <interface name="org.stillo.QuickSettings1">
    <method name="GetItems"><arg type="a(sssb)" direction="out"/></method>
    <method name="SetActive"><arg type="s" direction="in"/><arg type="b" direction="in"/></method>
    <signal name="ItemsChanged"/>
  </interface>
  <interface name="org.stillo.Shortcuts1">
    <method name="Activate"><arg type="s" direction="in"/><arg type="u" direction="in"/></method>
  </interface>
</node>"""
WORDS = ("awake", "sleep", "caffeine", "inhibit", "screen")
DEFAULTS = {"screen": "true", "announce": "true"}  # the same as Default= in the manifest


def setting(key):
    """A boolean setting, read when it is needed so a change in Settings applies the next time."""
    keyfile = GLib.KeyFile()
    try:
        keyfile.load_from_file(os.environ.get("STILLO_PLUGIN_SETTINGS", ""), GLib.KeyFileFlags.NONE)
        value = keyfile.get_string("Settings", key)
    except GLib.Error:
        value = DEFAULTS[key]
    return value.strip().lower() in ("true", "1", "yes")


class KeepAwake:
    def __init__(self):
        self.inhibitor = None
        self.bus = None

    @property
    def active(self):
        return self.inhibitor is not None and self.inhibitor.poll() is None

    def set_active(self, value):
        if value == self.active:
            return
        if value:
            what = "idle:sleep" if setting("screen") else "sleep"
            self.inhibitor = subprocess.Popen(
                ["systemd-inhibit", "--what=" + what, "--who=Keep Awake", "--why=Turned on from Stillo",
                 "--mode=block", "sleep", "infinity"], start_new_session=True)
        else:
            os.killpg(self.inhibitor.pid, signal.SIGTERM)
            self.inhibitor.wait()
            self.inhibitor = None
        self.bus.emit_signal(None, "/org/stillo/QuickSettings", "org.stillo.QuickSettings1", "ItemsChanged", None)
        if setting("announce"):
            screen = " or blank the screen" if setting("screen") else ""
            self.notify("Keep awake is on" if value else "Keep awake is off",
                        "The computer will not sleep%s." % screen if value else "Normal power saving is back.")

    def notify(self, summary, body):
        self.bus.call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                      "org.freedesktop.Notifications", "Notify",
                      GLib.Variant("(susssasa{sv}i)", ("Keep Awake", 0, "preferences-desktop-screensaver-symbolic",
                                                       summary, body, [], {}, 3000)),
                      None, Gio.DBusCallFlags.NONE, 1000, None, None)

    def call(self, connection, sender, path, interface, method, params, invocation):
        if interface == "org.stillo.SearchProvider1" and method == "GetResults":
            terms = params.unpack()[0]
            hit = terms and all(any(word.startswith(t) for word in WORDS) for t in terms)
            title = "Allow sleep again" if self.active else "Keep the computer awake"
            rows = [("toggle", title, "Keep Awake", "preferences-desktop-screensaver-symbolic")] if hit else []
            invocation.return_value(GLib.Variant("(a(ssss))", (rows,)))
        elif interface == "org.stillo.SearchProvider1" and method == "Activate":
            self.set_active(not self.active)
            invocation.return_value(None)
        elif method == "GetItems":
            items = [("keep-awake", "Keep awake", "preferences-desktop-screensaver-symbolic", self.active)]
            invocation.return_value(GLib.Variant("(a(sssb))", (items,)))
        elif method == "SetActive":
            item, value = params.unpack()
            if item == "keep-awake":
                self.set_active(value)
            invocation.return_value(None)
        elif interface == "org.stillo.Shortcuts1" and method == "Activate":
            if params.unpack()[0] == "toggle":
                self.set_active(not self.active)
            invocation.return_value(None)
        else:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", method)

    def run(self):
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        info = Gio.DBusNodeInfo.new_for_xml(NODE)
        paths = {"org.stillo.SearchProvider1": "/org/stillo/SearchProvider",
                 "org.stillo.QuickSettings1": "/org/stillo/QuickSettings",
                 "org.stillo.Shortcuts1": "/org/stillo/Shortcuts"}
        for interface in info.interfaces:
            self.bus.register_object(paths[interface.name], interface, self.call, None, None)
        loop = GLib.MainLoop()
        # The plugin is found under its ID, so it owns that name before answering.
        Gio.bus_own_name_on_connection(self.bus, PLUGIN_ID, Gio.BusNameOwnerFlags.NONE, None,
                                       lambda *args: loop.quit())
        try:  # PyGObject 3.50 moved this to GLibUnix; the 24.04 guest has the older name only
            from gi.repository import GLibUnix
            GLibUnix.signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, loop.quit)
        except (ImportError, AttributeError):
            GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, loop.quit)
        loop.run()
        if self.active:  # stop quietly: the session or the plugin is going away
            os.killpg(self.inhibitor.pid, signal.SIGTERM)


if __name__ == "__main__":
    KeepAwake().run()
