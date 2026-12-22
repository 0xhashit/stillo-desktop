#!/usr/bin/env python3
"""Check the example plugins and the stillo.py / stillo.js helpers on a private session bus.

Run by Meson inside dbus-run-session:  check-examples.py EXAMPLES_DIR SDK_DIR
Stand-ins replace everything a plugin talks to (notifications and Do Not Disturb, the top bar's
StatusNotifierWatcher, a media player, clipboard and terminal programs), so nothing reaches the real
desktop and no network is used. Each plugin's own --self-test runs first. Plugins whose interpreter is
missing are skipped, as the desktop would."""
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

from gi.repository import Gio, GLib

EXAMPLES, SDK = (os.path.abspath(p) for p in sys.argv[1:3])
failures, skipped = [], []

FAKES = """<node>
<interface name="org.freedesktop.Notifications">
  <method name="Notify"><arg type="s" direction="in"/><arg type="u" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="as" direction="in"/>
    <arg type="a{sv}" direction="in"/><arg type="i" direction="in"/><arg type="u" direction="out"/></method>
</interface>
<interface name="org.dunstproject.cmd0"><property name="paused" type="b" access="readwrite"/></interface>
<interface name="org.kde.StatusNotifierWatcher">
  <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
</interface>
<interface name="org.mpris.MediaPlayer2"><property name="Identity" type="s" access="read"/></interface>
<interface name="org.mpris.MediaPlayer2.Player">
  <method name="PlayPause"/><method name="Next"/><method name="Previous"/><method name="Stop"/>
  <method name="Play"/><method name="Pause"/>
  <property name="PlaybackStatus" type="s" access="read"/><property name="Metadata" type="a{sv}" access="read"/>
  <property name="CanGoNext" type="b" access="read"/><property name="CanGoPrevious" type="b" access="read"/>
</interface>
</node>"""


class Fakes:
    """Stand-in services, served from their own thread and bus connection."""

    def __init__(self):
        self.notes, self.items, self.player_calls = [], [], []
        self.paused = False
        ready = threading.Event()
        threading.Thread(target=self.serve, args=(ready,), daemon=True).start()
        ready.wait(5)

    def serve(self, ready):
        context = GLib.MainContext.new()
        context.push_thread_default()
        address = Gio.dbus_address_get_for_bus_sync(Gio.BusType.SESSION, None)
        flags = Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION
        bus = Gio.DBusConnection.new_for_address_sync(address, flags, None, None)
        info = Gio.DBusNodeInfo.new_for_xml(FAKES)
        objects = {"org.freedesktop.Notifications": "/org/freedesktop/Notifications",
                   "org.dunstproject.cmd0": "/org/freedesktop/Notifications",
                   "org.kde.StatusNotifierWatcher": "/StatusNotifierWatcher",
                   "org.mpris.MediaPlayer2": "/org/mpris/MediaPlayer2",
                   "org.mpris.MediaPlayer2.Player": "/org/mpris/MediaPlayer2"}
        for interface in info.interfaces:
            bus.register_object(objects[interface.name], interface, self.call, self.get, self.set)
        for name in ("org.freedesktop.Notifications", "org.kde.StatusNotifierWatcher",
                     "org.mpris.MediaPlayer2.fakeplayer"):
            bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                          GLib.Variant("(su)", (name, 4)), None, Gio.DBusCallFlags.NONE, 2000, None)
        ready.set()
        GLib.MainLoop.new(context, False).run()

    def call(self, bus, sender, path, interface, method, params, invocation):
        if method == "Notify":
            self.notes.append(params.unpack()[3])
            invocation.return_value(GLib.Variant("(u)", (len(self.notes),)))
            return
        if method == "RegisterStatusNotifierItem":
            self.items.append((sender, params.unpack()[0]))
        else:
            self.player_calls.append(method)
        invocation.return_value(None)

    def get(self, bus, sender, path, interface, name):
        values = {"paused": GLib.Variant("b", self.paused), "Identity": GLib.Variant("s", "Fake Player"),
                  "PlaybackStatus": GLib.Variant("s", "Playing"), "CanGoNext": GLib.Variant("b", True),
                  "CanGoPrevious": GLib.Variant("b", True),
                  "Metadata": GLib.Variant("a{sv}", {"xesam:title": GLib.Variant("s", "Test Song"),
                                                     "xesam:artist": GLib.Variant("as", ["Tester"])})}
        return values.get(name)

    def set(self, bus, sender, path, interface, name, value):
        if name == "paused":
            self.paused = value.unpack()
        return True


bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
fakes = Fakes()


def call(name, path, interface, method, signature=None, *args, reply=None):
    params = GLib.Variant(signature, args) if signature else None
    result = bus.call_sync(name, path, interface, method, params,
                           GLib.VariantType.new(reply) if reply else None, Gio.DBusCallFlags.NONE, 3000, None)
    return result.unpack() if result else None


def check(plugin, what, ok, detail=""):
    if not ok:
        failures.append("%s: %s %s" % (plugin, what, detail))
        print("  FAIL", what, detail)
    else:
        print("  ok  ", what)


def wait_for(predicate, seconds=5.0):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if predicate():
            return True
        time.sleep(0.05)
    return False


def has_owner(name):
    return call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                "(s)", name)[0]


def search(pid, *terms):
    return call(pid, "/org/stillo/SearchProvider", "org.stillo.SearchProvider1", "GetResults", "(as)",
                list(terms))[0]


def activate(pid, result):
    call(pid, "/org/stillo/SearchProvider", "org.stillo.SearchProvider1", "Activate", "(sasu)", result, [], 0)


def quick(pid, method, signature=None, *args):
    return call(pid, "/org/stillo/QuickSettings", "org.stillo.QuickSettings1", method, signature, *args)


def shortcut(pid, action):
    call(pid, "/org/stillo/Shortcuts", "org.stillo.Shortcuts1", "Activate", "(su)", action, 0)


def layout(pid):
    revision, (root, props, children) = call(pid, "/MenuBar", "com.canonical.dbusmenu", "GetLayout", "(iias)",
                                              0, -1, [])
    return [child[1].get("label", "") for child in children]


def item_property(pid, name):
    return call(pid, "/StatusNotifierItem", "org.freedesktop.DBus.Properties", "Get", "(ss)",
                "org.kde.StatusNotifierItem", name)[0]


def widgets(pid):
    return dict(call(pid, "/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1", "GetWidgets",
                     reply="(a(sa{sv}))")[0])


def read(path):
    try:
        with open(path, encoding="utf-8") as file:
            return file.read()
    except OSError:
        return ""


with tempfile.TemporaryDirectory(prefix="stillo-examples-") as tmp:
    home = os.path.join(tmp, "home")
    tools = os.path.join(tmp, "bin")
    for d in (home, tools, os.path.join(home, ".ssh"), os.path.join(home, ".config/chromium/Default")):
        os.makedirs(d, exist_ok=True)
    # Stand-in clipboard and terminal programs that record what they were given.
    with open(os.path.join(tools, "xclip"), "w") as f:
        f.write("#!/bin/sh\ncat > \"%s/copied\"\n" % tmp)
    with open(os.path.join(tools, "xdg-terminal-exec"), "w") as f:
        f.write("#!/bin/sh\necho \"$@\" > \"%s/terminal\"\n" % tmp)
    for tool in ("xclip", "xdg-terminal-exec"):
        os.chmod(os.path.join(tools, tool), 0o755)
    with open(os.path.join(home, ".ssh/config"), "w") as f:
        f.write("Host web1 web2\n  User tester\nHost *.lab\n")
    with open(os.path.join(home, ".config/chromium/Default/Bookmarks"), "w") as f:
        f.write('{"roots": {"bookmark_bar": {"type": "folder", "children": '
                '[{"type": "url", "name": "Stillo handbook", "url": "https://stillo.test/handbook"}]}}}')

    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=os.path.join(home, ".config"),
               XDG_STATE_HOME=os.path.join(home, ".local/state"), XDG_DATA_HOME=os.path.join(home, ".local/share"),
               XDG_RUNTIME_DIR=tmp, PATH=tools + ":" + os.environ.get("PATH", ""),
               PYTHONPATH=SDK, GJS_PATH=SDK, PYTHONDONTWRITEBYTECODE="1")
    for variable in ("DISPLAY", "WAYLAND_DISPLAY", "GDK_BACKEND"):
        env.pop(variable, None)

    def settings_file(pid):
        return os.path.join(tmp, pid + ".ini")

    def write_settings(pid, **values):
        with open(settings_file(pid), "w") as f:
            f.write("[Settings]\n" + "".join("%s=%s\n" % item for item in values.items()))

    def run(folder, program, pid, checks, settings=None):
        path = os.path.join(EXAMPLES, folder, program)
        interpreter = "gjs" if program.endswith(".js") else "python3"
        print(pid)
        if not shutil.which(interpreter):
            skipped.append(pid)
            print("  skip: %s is not installed" % interpreter)
            return
        test = subprocess.run([interpreter, path, "--self-test"], env=env, capture_output=True, text=True,
                              timeout=30)
        check(pid, "self-test", test.returncode == 0, test.stdout + test.stderr)
        if settings:
            write_settings(pid, **settings)
        child = subprocess.Popen([path], cwd=os.path.join(EXAMPLES, folder),
                                 env=dict(env, STILLO_PLUGIN_ID=pid, STILLO_PLUGIN_SETTINGS=settings_file(pid)))
        try:
            if not wait_for(lambda: has_owner(pid) or child.poll() is not None):
                check(pid, "owns its ID on the bus", False)
                return
            check(pid, "owns its ID on the bus", has_owner(pid))
            checks(pid)
        except GLib.Error as error:
            check(pid, "D-Bus calls", False, error.message)
        finally:
            child.terminate()
            try:
                code = child.wait(5)
            except subprocess.TimeoutExpired:
                child.kill()
                code = "hung"
            check(pid, "exits cleanly on SIGTERM", code == 0, "status %s" % code)

    def calculator(pid):
        rows = search(pid, "2", "+", "2")
        check(pid, "adds", rows and rows[0][1] == "= 4", rows)
        check(pid, "plain words are not sums", search(pid, "firefox") == [])
        rows = search(pid, "12", "km", "in", "mi")
        check(pid, "converts units", rows and rows[0][1].startswith("= 7.45"), rows)
        activate(pid, "answer")
        check(pid, "Enter copies the result", wait_for(lambda: read(os.path.join(tmp, "copied")) == "7.456454"),
              read(os.path.join(tmp, "copied")))
        write_settings(pid, decimals=2, currency="false")
        check(pid, "follows its settings", wait_for(lambda: search(pid, "1/3")[0][1] == "= 0.33"),
              search(pid, "1/3"))

    def emoji(pid):
        rows = search(pid, ":euro")
        check(pid, "finds the euro sign", rows and rows[0][0] == "€", rows)
        check(pid, "stays quiet without a colon", search(pid, "euro") == [])
        activate(pid, "😀")
        check(pid, "Enter copies the character", wait_for(lambda: read(os.path.join(tmp, "copied")) == "😀"))

    def clipboard(pid):
        items = quick(pid, "GetItems")[0]
        check(pid, "adds a Clipboard pill", items and items[0][0] == "history", items)
        subtitle, entries = quick(pid, "GetMenu", "(s)", "history")
        check(pid, "starts empty", subtitle == "Empty", subtitle)
        quick(pid, "ActivateEntry", "(ss)", "history", "pause")
        subtitle, entries = quick(pid, "GetMenu", "(s)", "history")
        check(pid, "pauses", subtitle == "Paused" and any(e[0] == "pause" and e[3] for e in entries), entries)
        check(pid, "search needs the clip keyword", search(pid, "anything") == [])
        check(pid, "writes nothing to disk by default",
              not os.path.exists(os.path.join(home, ".local/state/stillo/clipboard-history.json")))

    def focus(pid):
        check(pid, "registers a top-bar item", wait_for(lambda: any(i[1] == "/StatusNotifierItem"
                                                                     for i in fakes.items)))
        labels = layout(pid)
        check(pid, "menu offers a focus session", any(l.startswith("Focus for 25") for l in labels), labels)
        fakes.paused = False
        shortcut(pid, "toggle")
        check(pid, "shortcut starts focus", wait_for(lambda: quick(pid, "GetItems")[0][0][3]))
        check(pid, "turns on Do Not Disturb", wait_for(lambda: fakes.paused))
        check(pid, "shows the time left", wait_for(lambda: item_property(pid, "XAyatanaLabel") == "25m"),
              item_property(pid, "XAyatanaLabel"))
        shortcut(pid, "toggle")
        check(pid, "restores Do Not Disturb", wait_for(lambda: not fakes.paused))

    def media(pid):
        check(pid, "shows the playing song", wait_for(lambda: quick(pid, "GetItems")[0][0][1] == "Tester – Test Song"),
              quick(pid, "GetItems"))
        subtitle, entries = quick(pid, "GetMenu", "(s)", "media")
        check(pid, "menu has Pause and Next", [e[0] for e in entries][:3] == ["play-pause", "previous", "next"],
              entries)
        quick(pid, "ActivateEntry", "(ss)", "media", "play-pause")
        shortcut(pid, "next")
        check(pid, "controls the player", wait_for(lambda: fakes.player_calls[-2:] == ["PlayPause", "Next"]),
              fakes.player_calls)
        rows = search(pid, "next")
        check(pid, "search offers Next track", rows and rows[0][0] == "next", rows)

    def bookmarks(pid):
        rows = search(pid, "handbook")
        check(pid, "finds a Chromium bookmark", rows and rows[0][0] == "https://stillo.test/handbook", rows)
        rows = search(pid, "ssh", "web")
        check(pid, "finds SSH hosts", [r[0] for r in rows] == ["ssh://web1", "ssh://web2"], rows)
        activate(pid, "ssh://web1")
        check(pid, "opens ssh in a terminal", wait_for(lambda: read(os.path.join(tmp, "terminal")).strip() == "ssh web1"))
        write_settings(pid, ssh="false")
        check(pid, "follows its settings", wait_for(lambda: search(pid, "ssh", "web") == [], 10))

    def weather(pid):
        owner = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
                     "(s)", pid, reply="(s)")[0]
        check(pid, "registers a top-bar item", wait_for(lambda: any(i[0] == owner for i in fakes.items)),
              fakes.items)
        labels = layout(pid)
        check(pid, "asks for a city first", "Choose a city in the plugin's settings" in labels, labels)
        rows = search(pid, "weather")
        check(pid, "answers 'weather' in search", rows and rows[0][0] == "settings", rows)
        card = widgets(pid).get("now", {})
        check(pid, "offers a desktop widget", card.get("caption") == "Choose a city in the plugin's settings"
              and card.get("sizes") == ["small", "medium"], card)

    def news(pid):
        card = widgets(pid).get("headlines", {})
        check(pid, "offers a desktop widget", card.get("size") == "medium" and card.get("tint") == "red", card)
        check(pid, "asks for a feed first", card.get("caption") == "Add a feed in the plugin's settings.", card)
        feed = os.path.join(tmp, "feed.xml")
        with open(feed, "w") as f:
            f.write("<rss><channel><title>Lab News - World</title><item><title>Lab headline</title>"
                    "<link>https://stillo.test/1</link></item></channel></rss>")
        import news as module  # the plugin's own parser, on a file instead of the network
        sys.path.pop(0)
        with open(feed, "rb") as f:
            source, entries = module.parse(f.read())
        with open(feed, "w") as f:
            f.write('<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#" xmlns="http://purl.org/rss/1.0/">'
                    "<channel><title>Lab RDF</title></channel><item><title>RDF headline</title>"
                    "<link>https://stillo.test/2</link></item></rdf:RDF>")
        with open(feed, "rb") as f:
            rdf = module.parse(f.read())
        check(pid, "reads RSS 1.0", rdf == ("Lab RDF", [("RDF headline", "https://stillo.test/2", 0)]), rdf)
        check(pid, "reads RSS", source == "Lab News - World" and entries[0][:2] == ("Lab headline", "https://stillo.test/1"),
              entries)

    run("calculator", "calculator.js", "org.stillo.example-calculator", calculator, {"currency": "false"})
    run("emoji", "emoji.js", "org.stillo.example-emoji", emoji)
    run("clipboard-history", "clipboard-history.py", "org.stillo.example-clipboard", clipboard)
    run("focus-timer", "focus-timer.js", "org.stillo.example-focus", focus)
    run("media-controls", "media-controls.py", "org.stillo.example-media", media)
    run("bookmarks", "bookmarks.py", "org.stillo.example-bookmarks", bookmarks)
    run("weather", "weather.py", "org.stillo.example-weather", weather)
    sys.path.insert(0, os.path.join(EXAMPLES, "news"))
    run("news", "news.py", "org.stillo.example-news", news, {"feeds": ""})

    # The JavaScript helper's desktop widget, through a plugin of a few lines.
    print("org.stillo.test-js-widget")
    if shutil.which("gjs"):
        script = os.path.join(tmp, "widget.js")
        with open(script, "w") as f:
            f.write("const Stillo = imports.stillo;\n"
                    "const plugin = new Stillo.Plugin('org.stillo.test-js-widget');\n"
                    "const w = plugin.widget('load', 'Load', {size: 'medium', sizes: ['small', 'medium', 'extra-large'],\n"
                    "    onActivate: item => print('clicked ' + item)});\n"
                    "w.update({gauges: [new Stillo.Gauge('CPU', '12%', 0.12)], rows: [new Stillo.Row('Up', '3 KiB/s'), new Stillo.Row('Open', '7', {id: 'open'})],\n"
                    "    items: [new Stillo.Item('a', 'First', 'now')], chart: [0.1, 2, -1],\n"
                    "    sections: [new Stillo.Section('Reviews', [new Stillo.Item('r1', 'Fix it')], {badge: '1'})]});\n"
                    "plugin.run();\n")
        child = subprocess.Popen(["gjs", script], env=env)
        pid = "org.stillo.test-js-widget"
        try:
            if wait_for(lambda: has_owner(pid)):
                card = widgets(pid).get("load", {})
                check(pid, "offers a desktop widget", card.get("size") == "medium" and
                      card.get("gauges") == [("CPU", "12%", 0.12)] and card.get("rows") == [("", "Up", "3 KiB/s"), ("", "Open", "7")] and card.get("row-ids") == ["", "open"] and
                      card.get("items") == [("a", "First", "now")] and card.get("chart") == [0.1, 1.0, 0.0] and
                      card.get("sections") == [("Reviews", "1", [("r1", "Fix it", "")])], card)
            else:
                check(pid, "owns its ID on the bus", False)
        finally:
            child.terminate()
            child.wait(5)
    else:
        skipped.append("org.stillo.test-js-widget")

print("\n%d failure(s), skipped: %s" % (len(failures), ", ".join(skipped) or "none"))
for failure in failures:
    print("FAIL", failure)
sys.exit(1 if failures else 0)
