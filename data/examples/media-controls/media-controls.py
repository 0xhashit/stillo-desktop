#!/usr/bin/env python3
"""Media Controls: an example Stillo plugin in Python, built on the stillo.py helper.

Controls whatever is playing (a browser tab, Spotify, VLC, mpv with mpris, Rhythmbox ...) through the
standard MPRIS D-Bus interface:

- a Media pill in the quick settings panel with the current song, Play/Pause, Next, Previous, and a
  choice of player when several are open,
- the keyboard's media keys (Play/Pause, Next, Previous, Stop),
- "play", "pause", "next" or "previous" in the overview search,
- optionally the current song in the top bar (Settings > Plugins > Media Controls).

It shows how to follow other D-Bus services: names appearing and going away, and their
PropertiesChanged signals. Run `media-controls.py --self-test` to check the formatting logic."""
import sys

from gi.repository import Gio, GLib

PREFIX = "org.mpris.MediaPlayer2."
PATH = "/org/mpris/MediaPlayer2"
PLAYER = "org.mpris.MediaPlayer2.Player"
ROOT = "org.mpris.MediaPlayer2"


def describe(metadata, identity):
    """'Artist – Title' from MPRIS metadata, falling back to the player's name."""
    title = str(metadata.get("xesam:title") or "").strip()
    artists = metadata.get("xesam:artist") or []
    if isinstance(artists, str):
        artists = [artists]
    artist = ", ".join(a for a in artists if a)
    if title and artist:
        return "%s – %s" % (artist, title)
    return title or identity or "Nothing playing"


def shorten(text, width=28):
    return text if len(text) <= width else text[:width - 1] + "…"


def self_test():
    assert describe({"xesam:title": "Song", "xesam:artist": ["A", "B"]}, "VLC") == "A, B – Song"
    assert describe({"xesam:title": "Song"}, "VLC") == "Song"
    assert describe({}, "VLC") == "VLC"
    assert describe({}, "") == "Nothing playing"
    assert shorten("x" * 40, 10) == "x" * 9 + "…"
    print("all passed")
    return 0


class Player:
    def __init__(self, name):
        self.name, self.identity, self.status, self.metadata = name, name[len(PREFIX):], "Stopped", {}
        self.can_next = self.can_previous = True
        self.order = 0  # when it last started playing, to pick the one the user cares about


class MediaControls:
    def __init__(self, plugin):
        self.plugin = plugin
        self.bus = plugin.bus
        self.players = {}
        self.chosen = None   # a name the user picked, or None to follow the last one that played
        self.counter = 0
        self.pill = plugin.quick_setting("media", "Media", icon="multimedia-player-symbolic", menu=self.menu,
                                         on_entry=self.entry)
        self.top = None
        plugin.search(self.search, self.activate)
        for action in ("play-pause", "next", "previous", "stop"):
            plugin.shortcut(action, lambda action=action: self.command(action))
        plugin.on_settings_changed(lambda keys: self.refresh())
        self.bus.signal_subscribe("org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
                                  "/org/freedesktop/DBus", None, Gio.DBusSignalFlags.NONE, self.owner_changed)
        self.bus.signal_subscribe(None, "org.freedesktop.DBus.Properties", "PropertiesChanged", PATH, None,
                                  Gio.DBusSignalFlags.NONE, self.properties_changed)
        names = self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                   "ListNames", None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]
        for name in names:
            if name.startswith(PREFIX):
                self.add(name)
        self.refresh()

    # Following players.

    def add(self, name):
        player = self.players[name] = Player(name)
        self.bus.call(name, PATH, "org.freedesktop.DBus.Properties", "GetAll", GLib.Variant("(s)", (PLAYER,)),
                      None, Gio.DBusCallFlags.NONE, 2000, None, self.got_properties, name)
        self.bus.call(name, PATH, "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", (ROOT, "Identity")),
                      None, Gio.DBusCallFlags.NONE, 2000, None, self.got_identity, name)
        return player

    def got_properties(self, bus, result, name):
        try:
            self.update(name, bus.call_finish(result).unpack()[0])
        except GLib.Error:
            pass

    def got_identity(self, bus, result, name):
        try:
            if name in self.players:
                self.players[name].identity = bus.call_finish(result).unpack()[0]
                self.refresh()
        except GLib.Error:
            pass

    def update(self, name, values):
        player = self.players.get(name)
        if not player:
            return
        if "PlaybackStatus" in values:
            if values["PlaybackStatus"] == "Playing" and player.status != "Playing":
                self.counter += 1
                player.order = self.counter
            player.status = values["PlaybackStatus"]
        if "Metadata" in values:
            player.metadata = values["Metadata"]
        player.can_next = values.get("CanGoNext", player.can_next)
        player.can_previous = values.get("CanGoPrevious", player.can_previous)
        self.refresh()

    def owner_changed(self, bus, sender, path, interface, signal, params):
        name, old, new = params.unpack()
        if not name.startswith(PREFIX):
            return
        if new and not old:
            self.add(name)
        elif old and not new:
            self.players.pop(name, None)
            if self.chosen == name:
                self.chosen = None
            self.refresh()

    def properties_changed(self, bus, sender, path, interface, signal, params):
        changed_interface, values, _invalidated = params.unpack()
        if changed_interface != PLAYER:
            return
        # Signals carry the unique name (":1.42"); find the player that owns it.
        for name in self.players:
            try:
                owner = bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                      "GetNameOwner", GLib.Variant("(s)", (name,)), None,
                                      Gio.DBusCallFlags.NONE, 500, None).unpack()[0]
            except GLib.Error:
                continue
            if owner == sender:
                self.update(name, values)

    def current(self):
        if self.chosen in self.players:
            return self.players[self.chosen]
        if not self.players:
            return None
        playing = [p for p in self.players.values() if p.status == "Playing"]
        return max(playing or self.players.values(), key=lambda p: p.order)

    # Commands.

    def command(self, action):
        player = self.current()
        if not player:
            return
        method = {"play-pause": "PlayPause", "next": "Next", "previous": "Previous", "stop": "Stop",
                  "play": "Play", "pause": "Pause"}[action]
        self.bus.call(player.name, PATH, PLAYER, method, None, None, Gio.DBusCallFlags.NONE, 2000, None, None)

    # What the desktop shows.

    def refresh(self):
        player = self.current()
        playing = bool(player and player.status == "Playing")
        label = shorten(describe(player.metadata, "")) if player and player.metadata.get("xesam:title") else "Media"
        icon = "media-playback-pause-symbolic" if playing else "multimedia-player-symbolic"
        self.pill.update(label=label, icon=icon, active=playing)
        wanted = self.plugin.settings["top-bar"] and player is not None
        if wanted and not self.top:
            self.top = self.plugin.indicator("multimedia-player-symbolic", title="Media Controls",
                                             menu=self.top_menu, on_activate=lambda: self.command("play-pause"),
                                             on_scroll=self.scrolled)
        if self.top:
            self.top.set_visible(wanted)
            self.top.set_label(shorten(describe(player.metadata, player.identity), int(self.plugin.settings.get("width", 32)))
                               if wanted else "")
            self.top.set_icon(icon)
            self.top.refresh_menu()

    def scrolled(self, delta, orientation):
        self.command("next" if delta > 0 else "previous")

    def menu(self):
        player = self.current()
        if not player:
            return "No player is open", []
        playing = player.status == "Playing"
        entries = [stillo.Entry("play-pause", "Pause" if playing else "Play",
                                "media-playback-pause-symbolic" if playing else "media-playback-start-symbolic")]
        if player.can_previous:
            entries.append(stillo.Entry("previous", "Previous", "media-skip-backward-symbolic"))
        if player.can_next:
            entries.append(stillo.Entry("next", "Next", "media-skip-forward-symbolic"))
        if len(self.players) > 1:
            for p in sorted(self.players.values(), key=lambda p: p.identity.lower()):
                entries.append(stillo.Entry("player:" + p.name, p.identity, "multimedia-player-symbolic",
                                            p is player))
        return describe(player.metadata, player.identity), entries

    def top_menu(self):
        subtitle, entries = self.menu()
        rows = [stillo.MenuItem(subtitle, enabled=False), stillo.MenuItem.divider()]
        for entry in entries:
            rows.append(stillo.MenuItem(entry.label, on_click=lambda e=entry.id: self.entry(e),
                                        checked=entry.checked if entry.id.startswith("player:") else None,
                                        radio=True))
        return rows

    def entry(self, entry):
        if entry.startswith("player:"):
            self.chosen = entry[len("player:"):]
            self.refresh()
        else:
            self.command(entry)

    def search(self, terms):
        words = {"play": "play", "pause": "pause", "resume": "play", "next": "next", "skip": "next",
                 "previous": "previous", "back": "previous", "stop": "stop"}
        player = self.current()
        if not player or len(terms) != 1:
            return []
        actions = sorted({words[w] for w in words if w.startswith(terms[0])})
        titles = {"play": "Play", "pause": "Pause", "next": "Next track", "previous": "Previous track",
                  "stop": "Stop"}
        return [stillo.Result(a, titles[a], "%s · %s" % (player.identity, describe(player.metadata, "")),
                              "media-playback-start-symbolic") for a in actions]

    def activate(self, result, terms):
        self.command(result)


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    import stillo
    MediaControls(stillo.Plugin()).plugin.run()
