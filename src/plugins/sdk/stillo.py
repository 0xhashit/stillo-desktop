"""Stillo plugin helper for Python.

A Stillo plugin is a separate program that talks to the desktop over the session D-Bus. This module
does the D-Bus part, so a plugin only says what it offers:

    import stillo

    plugin = stillo.Plugin()

    def toggle(active):
        print("now", active)

    plugin.quick_setting("demo", "Demo", icon="starred-symbolic", on_toggle=toggle)
    plugin.run()

Everything here is plugin API v1: search results, quick settings (with optional submenus), shortcuts,
a top-bar item with a menu (StatusNotifierItem and com.canonical.dbusmenu, no GTK needed), the
plugin's own settings from Settings > Plugins, notifications, Do Not Disturb, the clipboard and
launching things. The reference is PLUGINS.md beside the example plugins.

The desktop puts this module on PYTHONPATH for every plugin it starts. A plugin that must also run on
an older Stillo can ship a copy of this file next to itself. Needs Python 3.8+ and PyGObject.
"""

import os
import shutil
import signal
import subprocess
import sys

import gi
from gi.repository import Gio, GLib

__all__ = ["Plugin", "Result", "Entry", "MenuItem", "QuickSetting", "Indicator", "Widget", "Gauge", "Row", "Item", "Section",
           "API_VERSION"]
__version__ = "1.0"
API_VERSION = 1

SEARCH_PATH, SEARCH = "/org/stillo/SearchProvider", "org.stillo.SearchProvider1"
QUICK_PATH, QUICK = "/org/stillo/QuickSettings", "org.stillo.QuickSettings1"
SHORTCUT_PATH, SHORTCUTS = "/org/stillo/Shortcuts", "org.stillo.Shortcuts1"
WIDGETS_PATH, WIDGETS = "/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1"
ITEM_PATH, ITEM = "/StatusNotifierItem", "org.kde.StatusNotifierItem"
MENU_PATH, MENU = "/MenuBar", "com.canonical.dbusmenu"
WATCHER = "org.kde.StatusNotifierWatcher"

_XML = {
    SEARCH: """<interface name="org.stillo.SearchProvider1">
      <method name="GetResults"><arg type="as" direction="in"/><arg type="a(ssss)" direction="out"/></method>
      <method name="Activate"><arg type="s" direction="in"/><arg type="as" direction="in"/>
        <arg type="u" direction="in"/></method></interface>""",
    QUICK: """<interface name="org.stillo.QuickSettings1">
      <method name="GetItems"><arg type="a(sssb)" direction="out"/></method>
      <method name="SetActive"><arg type="s" direction="in"/><arg type="b" direction="in"/></method>
      <method name="GetMenu"><arg type="s" direction="in"/><arg type="s" direction="out"/>
        <arg type="a(sssb)" direction="out"/></method>
      <method name="ActivateEntry"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
      <signal name="ItemsChanged"/></interface>""",
    WIDGETS: """<interface name="org.stillo.DesktopWidgets1">
      <method name="GetWidgets"><arg type="a(sa{sv})" direction="out"/></method>
      <method name="Activate"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
      <signal name="WidgetsChanged"/></interface>""",
    SHORTCUTS: """<interface name="org.stillo.Shortcuts1">
      <method name="Activate"><arg type="s" direction="in"/><arg type="u" direction="in"/></method></interface>""",
    ITEM: """<interface name="org.kde.StatusNotifierItem">
      <property name="Category" type="s" access="read"/><property name="Id" type="s" access="read"/>
      <property name="Title" type="s" access="read"/><property name="Status" type="s" access="read"/>
      <property name="IconName" type="s" access="read"/><property name="Menu" type="o" access="read"/>
      <property name="ItemIsMenu" type="b" access="read"/><property name="XAyatanaLabel" type="s" access="read"/>
      <property name="XAyatanaLabelGuide" type="s" access="read"/>
      <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
      <method name="Activate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
      <method name="SecondaryActivate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
      <method name="ContextMenu"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
      <method name="Scroll"><arg type="i" direction="in"/><arg type="s" direction="in"/></method>
      <signal name="NewTitle"/><signal name="NewIcon"/><signal name="NewToolTip"/>
      <signal name="NewStatus"><arg type="s"/></signal>
      <signal name="XAyatanaNewLabel"><arg type="s"/><arg type="s"/></signal></interface>""",
    MENU: """<interface name="com.canonical.dbusmenu">
      <property name="Version" type="u" access="read"/><property name="TextDirection" type="s" access="read"/>
      <property name="Status" type="s" access="read"/><property name="IconThemePath" type="as" access="read"/>
      <method name="GetLayout"><arg type="i" direction="in"/><arg type="i" direction="in"/>
        <arg type="as" direction="in"/><arg type="u" direction="out"/><arg type="(ia{sv}av)" direction="out"/></method>
      <method name="GetGroupProperties"><arg type="ai" direction="in"/><arg type="as" direction="in"/>
        <arg type="a(ia{sv})" direction="out"/></method>
      <method name="GetProperty"><arg type="i" direction="in"/><arg type="s" direction="in"/>
        <arg type="v" direction="out"/></method>
      <method name="Event"><arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="in"/>
        <arg type="u" direction="in"/></method>
      <method name="EventGroup"><arg type="a(isvu)" direction="in"/><arg type="ai" direction="out"/></method>
      <method name="AboutToShow"><arg type="i" direction="in"/><arg type="b" direction="out"/></method>
      <method name="AboutToShowGroup"><arg type="ai" direction="in"/><arg type="ai" direction="out"/>
        <arg type="ai" direction="out"/></method>
      <signal name="ItemsPropertiesUpdated"><arg type="a(ia{sv})"/><arg type="a(ias)"/></signal>
      <signal name="LayoutUpdated"><arg type="u"/><arg type="i"/></signal>
      <signal name="ItemActivationRequested"><arg type="i"/><arg type="u"/></signal></interface>""",
}


def _interface(name):
    return Gio.DBusNodeInfo.new_for_xml("<node>%s</node>" % _XML[name]).interfaces[0]


class Result:
    """One search result. `id` comes back to the activate callback."""

    def __init__(self, id, title, description="", icon=""):
        self.id, self.title, self.description, self.icon = str(id), str(title), str(description), str(icon)


class Entry:
    """One choice in a quick setting's submenu. `id` comes back to on_entry."""

    def __init__(self, id, label, icon="", checked=False):
        self.id, self.label, self.icon, self.checked = str(id), str(label), str(icon), bool(checked)


class MenuItem:
    """One row of a top-bar menu.

    `checked` None makes a plain row, True or False a check row; `radio=True` draws it as a radio.
    `separator=True` makes a divider. `on_click` gets no arguments. `icon` is an icon name; `icon_data`
    (PNG bytes) is a picture of the plugin's own, such as a coloured dot, and wins over `icon`."""

    def __init__(self, label="", on_click=None, checked=None, radio=False, enabled=True, icon="",
                 separator=False, icon_data=None):
        self.label, self.on_click, self.checked, self.radio = label, on_click, checked, radio
        self.enabled, self.icon, self.separator, self.icon_data = enabled, icon, separator, icon_data

    @classmethod
    def divider(cls):
        return cls(separator=True)


class QuickSetting:
    """A pill in the top bar's quick settings panel. Change it with update(); the panel follows."""

    def __init__(self, plugin, id, label, icon, active, on_toggle, menu, on_entry):
        self._plugin, self.id, self.label, self.icon, self.active = plugin, id, label, icon, bool(active)
        self.on_toggle, self.menu, self.on_entry = on_toggle, menu, on_entry

    def update(self, label=None, icon=None, active=None):
        if label is not None:
            self.label = label
        if icon is not None:
            self.icon = icon
        if active is not None:
            self.active = bool(active)
        self._plugin._quick_changed()


class Gauge:
    """A ring in a desktop widget: `fraction` from 0 to 1 fills it; -1 shows the value without a ring."""

    def __init__(self, label, value, fraction=-1.0):
        self.label, self.value, self.fraction = str(label), str(value), float(fraction)


class Row:
    """A line in a desktop widget: a label on the left and its value on the right. A row with an `id` is
    clickable, like an Item: the id comes back to on_activate."""

    def __init__(self, label, value, icon="", id=""):
        self.label, self.value, self.icon, self.id = str(label), str(value), str(icon), str(id)


class Item:
    """A clickable entry in a desktop widget, such as a headline. `id` comes back to on_activate."""

    def __init__(self, id, title, detail=""):
        self.id, self.title, self.detail = str(id), str(title), str(detail)


class Section:
    """A titled group of items in a desktop widget, such as "Review requests". `badge` is short text, such
    as a count, shown in the tint beside the title. A section with no items says "Nothing here". Wide
    widgets show sections side by side in columns."""

    def __init__(self, title, items=(), badge=""):
        self.title, self.items, self.badge = str(title), list(items), str(badge)


class Widget:
    """A widget on the desktop. The desktop draws it; change what it shows with update().

    `size` is "small" (1x1 grid cells), "medium" (2x1), "large" (2x2), "wide" (4x1) or "extra-large" (4x2),
    and `sizes` lists the ones the user may choose. The content fields are all optional: headline (large
    text such as "12°") with headline_icon and caption, gauges (Gauge), rows (Row), items (Item), sections
    (Section), chart (numbers from 0 to 1, latest last) with chart_label, and a footnote. A wide widget
    puts the headline, gauges, chart and rows on the left and the items and sections on the right. on_activate(item_id) runs on a click: item_id is "" for the widget itself."""

    _FIELDS = ("title", "icon", "tint", "headline", "headline_icon", "caption", "gauges", "rows", "items", "sections",
               "chart", "chart_label", "footnote")

    def __init__(self, plugin, id, title, icon, size, sizes, tint, on_activate):
        self._plugin, self.id, self.size, self.on_activate = plugin, str(id), size, on_activate
        self.sizes = list(sizes or [size])
        self.content = {"title": title, "icon": icon, "tint": tint}

    def update(self, **fields):
        for key, value in fields.items():
            if key not in self._FIELDS:
                raise TypeError("unknown widget field " + key)
            self.content[key] = value
        self._plugin._emit(WIDGETS_PATH, WIDGETS, "WidgetsChanged")

    def _variant(self):
        c, out = self.content, {"size": GLib.Variant("s", self.size), "sizes": GLib.Variant("as", self.sizes)}
        for key in ("title", "icon", "tint", "headline", "headline_icon", "caption", "chart_label", "footnote"):
            if c.get(key):
                out[key.replace("_", "-")] = GLib.Variant("s", str(c[key]))
        if c.get("gauges"):
            out["gauges"] = GLib.Variant("a(ssd)", [(g.label, g.value, g.fraction) for g in c["gauges"]])
        if c.get("rows"):
            out["rows"] = GLib.Variant("a(sss)", [(r.icon, r.label, r.value) for r in c["rows"]])
            if any(r.id for r in c["rows"]):
                out["row-ids"] = GLib.Variant("as", [r.id for r in c["rows"]])
        if c.get("items"):
            out["items"] = GLib.Variant("a(sss)", [(i.id, i.title, i.detail) for i in c["items"]])
        if c.get("sections"):
            out["sections"] = GLib.Variant("a(ssa(sss))", [(s.title, s.badge, [(i.id, i.title, i.detail) for i in s.items])
                                                           for s in c["sections"]])
        if c.get("chart"):
            out["chart"] = GLib.Variant("ad", [max(0.0, min(1.0, float(x))) for x in c["chart"]])
        return out


class Indicator:
    """An icon, optional text and optional menu in the top bar (a StatusNotifierItem).

    `menu` is a list of MenuItem, or a function returning one, called each time the menu opens. With a
    menu and no on_activate, a click opens the menu. on_activate and on_scroll are optional."""

    def __init__(self, plugin, icon, label, title, menu, on_activate, on_scroll):
        self._plugin, self.icon, self.label, self.title = plugin, icon, label or "", title
        self.menu, self.on_activate, self.on_scroll = menu, on_activate, on_scroll
        self.tooltip, self.visible = "", True
        self._items, self._revision = {}, 1

    def set_label(self, label):
        self.label = label or ""
        self._plugin._emit(ITEM_PATH, ITEM, "XAyatanaNewLabel", GLib.Variant("(ss)", (self.label, "")))

    def set_icon(self, icon):
        self.icon = icon
        self._plugin._emit(ITEM_PATH, ITEM, "NewIcon")

    def set_title(self, title):
        self.title = title
        self._plugin._emit(ITEM_PATH, ITEM, "NewTitle")

    def set_tooltip(self, text):
        self.tooltip = text
        self._plugin._emit(ITEM_PATH, ITEM, "NewToolTip")

    def set_visible(self, visible):
        self.visible = bool(visible)
        self._plugin._emit(ITEM_PATH, ITEM, "NewStatus", GLib.Variant("(s)", (self._status(),)))

    def set_menu(self, menu):
        self.menu = menu
        self.refresh_menu()

    def refresh_menu(self):
        """Tell the panel to fetch the menu again, for example after a check mark changed."""
        self._revision += 1
        self._plugin._emit(MENU_PATH, MENU, "LayoutUpdated", GLib.Variant("(ui)", (self._revision, 0)))

    def _status(self):
        return "Active" if self.visible else "Passive"

    def _rows(self):
        rows = self.menu() if callable(self.menu) else (self.menu or [])
        self._items = {n + 1: row for n, row in enumerate(rows)}
        return self._items

    @staticmethod
    def _properties(row):
        if row.separator:
            return {"type": GLib.Variant("s", "separator")}
        props = {"label": GLib.Variant("s", row.label), "enabled": GLib.Variant("b", bool(row.enabled))}
        if row.icon_data:
            props["icon-data"] = GLib.Variant("ay", bytes(row.icon_data))
        elif row.icon:
            props["icon-name"] = GLib.Variant("s", row.icon)
        if row.checked is not None:
            props["toggle-type"] = GLib.Variant("s", "radio" if row.radio else "checkmark")
            props["toggle-state"] = GLib.Variant("i", 1 if row.checked else 0)
        return props

    def _layout(self):
        rows = self._rows()
        children = [GLib.Variant("(ia{sv}av)", (n, self._properties(row), [])) for n, row in rows.items()]
        return (0, {"children-display": GLib.Variant("s", "submenu")}, children)


class _Settings:
    """The plugin's settings: defaults from [Setting <key>] groups in the manifest, overridden by what the
    user chose in Settings > Plugins. Read like a dict; values have the manifest's type."""

    def __init__(self, plugin_id):
        self._schema = {}
        self._values = {}
        self._callbacks = []
        manifest = os.environ.get("STILLO_PLUGIN_MANIFEST") or os.path.join(os.getcwd(), plugin_id + ".plugin")
        keyfile = GLib.KeyFile()
        try:
            keyfile.load_from_file(manifest, GLib.KeyFileFlags.NONE)
            for group in keyfile.get_groups()[0]:
                if group.startswith("Setting "):
                    key = group[len("Setting "):]
                    kind = _get(keyfile, group, "Type") or "text"
                    self._schema[key] = (kind, _get(keyfile, group, "Default") or "")
        except GLib.Error:
            pass
        self.path = os.environ.get("STILLO_PLUGIN_SETTINGS") or os.path.join(
            GLib.get_user_config_dir(), "stillo", "plugins", plugin_id + ".ini")
        self._load()
        self._monitor = Gio.File.new_for_path(self.path).monitor_file(Gio.FileMonitorFlags.NONE, None)
        self._monitor.connect("changed", self._file_changed)

    def _load(self):
        keyfile = GLib.KeyFile()
        stored = {}
        try:
            keyfile.load_from_file(self.path, GLib.KeyFileFlags.NONE)
            for key in keyfile.get_keys("Settings")[0]:
                stored[key] = keyfile.get_string("Settings", key)
        except GLib.Error:
            pass
        values = {}
        for key, (kind, default) in self._schema.items():
            values[key] = _convert(kind, stored.get(key, default), default)
        for key, raw in stored.items():
            values.setdefault(key, raw)
        changed = [k for k in set(values) | set(self._values) if values.get(k) != self._values.get(k)]
        self._values = values
        return changed

    def _file_changed(self, monitor, file, other, event):
        if event not in (Gio.FileMonitorEvent.CHANGES_DONE_HINT, Gio.FileMonitorEvent.CREATED,
                         Gio.FileMonitorEvent.DELETED, Gio.FileMonitorEvent.RENAMED, Gio.FileMonitorEvent.MOVED_IN):
            return
        changed = self._load()
        if changed:
            for callback in list(self._callbacks):
                callback(changed)

    def __getitem__(self, key):
        return self._values[key]

    def get(self, key, default=None):
        return self._values.get(key, default)

    def __contains__(self, key):
        return key in self._values

    def keys(self):
        return self._values.keys()

    def on_changed(self, callback):
        """callback(changed_keys) after the user changes a setting. Plugin.on_settings_changed does the same."""
        self._callbacks.append(callback)

    def set(self, key, value):
        """Store a value, as Settings would. Rarely needed: users change settings in Settings > Plugins."""
        keyfile = GLib.KeyFile()
        try:
            keyfile.load_from_file(self.path, GLib.KeyFileFlags.KEEP_COMMENTS)
        except GLib.Error:
            pass
        keyfile.set_string("Settings", key, ("true" if value else "false") if isinstance(value, bool) else str(value))
        os.makedirs(os.path.dirname(self.path), mode=0o700, exist_ok=True)
        keyfile.save_to_file(self.path)
        self._load()


def _get(keyfile, group, key):
    try:
        return keyfile.get_locale_string(group, key, None)
    except GLib.Error:
        return None


def _convert(kind, raw, default):
    if kind == "boolean":
        return str(raw).strip().lower() in ("true", "1", "yes")
    if kind == "number":
        for text in (raw, default, "0"):
            try:
                number = float(text)
                return int(number) if number.is_integer() else number
            except (TypeError, ValueError):
                continue
    return raw


class Plugin:
    """The running plugin. Declare what it offers, then call run().

    plugin.id, plugin.name and plugin.settings are ready after construction. Callbacks run on the GLib
    main loop, so they may freely call back into the plugin; do slow work with GLib or a thread."""

    def __init__(self, plugin_id=None):
        self.id = plugin_id or os.environ.get("STILLO_PLUGIN_ID") or "org.stillo.unnamed"
        self.name = self._manifest_name() or self.id
        self.settings = _Settings(self.id)
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.loop = GLib.MainLoop()
        self._results = self._activate_result = None
        self._quick = []
        self._shortcuts = {}
        self._indicator = None
        self._widgets = []
        self._stop = []
        self._registered = False

    def _manifest_name(self):
        keyfile = GLib.KeyFile()
        try:
            keyfile.load_from_file(os.environ.get("STILLO_PLUGIN_MANIFEST") or os.path.join(os.getcwd(), self.id + ".plugin"), GLib.KeyFileFlags.NONE)
            return keyfile.get_locale_string("Stillo Plugin", "Name", None)
        except GLib.Error:
            return None

    # What the plugin offers. Each needs the matching word in the manifest's Provides= line, except the
    # indicator, which every Stillo version shows.

    def search(self, results, activate):
        """results(terms) -> list of Result, called as the user types. Terms are lower case words.
        activate(result_id, terms) runs when a result is chosen. Answer within 0.45 s."""
        self._results, self._activate_result = results, activate

    def quick_setting(self, id, label, icon="", active=False, on_toggle=None, menu=None, on_entry=None):
        """Add a pill. Without `menu`, a click calls on_toggle(new_state). With `menu` (a function
        returning (subtitle, [Entry])), a click opens a submenu and on_entry(entry_id) runs."""
        item = QuickSetting(self, id, label, icon, active, on_toggle, menu, on_entry)
        self._quick.append(item)
        self._quick_changed()
        return item

    def shortcut(self, action, callback):
        """Run callback() for the [Shortcut <action>] group of the manifest."""
        self._shortcuts[action] = callback

    def indicator(self, icon, label="", title=None, menu=None, on_activate=None, on_scroll=None):
        """Show an item in the top bar. on_scroll(delta, orientation) is optional."""
        self._indicator = Indicator(self, icon, label, title or self.name, menu, on_activate, on_scroll)
        if self._registered:
            self._register_indicator()
        return self._indicator

    def widget(self, id, title, icon="", size="small", sizes=None, tint="", on_activate=None):
        """Add a desktop widget (Provides=desktop-widgets) and return it. Fill it with widget.update()."""
        item = Widget(self, id, title, icon, size, sizes, tint, on_activate)
        self._widgets.append(item)
        self._emit(WIDGETS_PATH, WIDGETS, "WidgetsChanged")
        return item

    def on_settings_changed(self, callback):
        """callback(changed_keys) after the user changes this plugin's settings."""
        self.settings._callbacks.append(callback)

    def on_stop(self, callback):
        """callback() just before the plugin exits, for cleanup."""
        self._stop.append(callback)

    # Things a plugin often does.

    def notify(self, summary, body="", icon="", timeout=4000, actions=None):
        """Show a notification. `actions` maps action id to label; returns nothing."""
        flat = []
        for key, label in (actions or {}).items():
            flat += [key, label]
        self.bus.call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                      "org.freedesktop.Notifications", "Notify",
                      GLib.Variant("(susssasa{sv}i)", (self.name, 0, icon, summary, body, flat, {}, timeout)),
                      None, Gio.DBusCallFlags.NONE, 1000, None, None)

    def do_not_disturb(self):
        """True while notifications are paused (Do Not Disturb)."""
        try:
            reply = self.bus.call_sync("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                       "org.freedesktop.DBus.Properties", "Get",
                                       GLib.Variant("(ss)", ("org.dunstproject.cmd0", "paused")),
                                       None, Gio.DBusCallFlags.NONE, 1000, None)
            return bool(reply.unpack()[0])
        except GLib.Error:
            return False

    def set_do_not_disturb(self, paused):
        """Pause or resume notifications, the same switch as in the clock's notification center."""
        self.bus.call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                      "org.freedesktop.DBus.Properties", "Set",
                      GLib.Variant("(ssv)", ("org.dunstproject.cmd0", "paused", GLib.Variant("b", bool(paused)))),
                      None, Gio.DBusCallFlags.NONE, 1000, None, None)

    def copy(self, text):
        """Put text on the clipboard. Returns False when no clipboard tool is installed
        (wl-clipboard on Wayland, xclip or xsel on Xorg)."""
        return copy_text(text)

    def open(self, uri):
        """Open a web address or file with the default app."""
        Gio.AppInfo.launch_default_for_uri(uri, None)

    def run_in_terminal(self, argv):
        """Open the user's terminal running argv, for example ["ssh", "host"]."""
        for terminal in (["xdg-terminal-exec"], ["stillo-terminal", "--"], ["x-terminal-emulator", "-e"]):
            if shutil.which(terminal[0]):
                subprocess.Popen(terminal + list(argv), start_new_session=True)
                return True
        return False

    def open_settings(self):
        """Open Settings > Plugins with this plugin's settings expanded."""
        subprocess.Popen(["stillo-settings", "--page", "plugins", "--plugin", self.id], start_new_session=True)

    def run(self):
        """Publish everything and serve until the desktop stops the plugin."""
        self._register()
        Gio.bus_own_name_on_connection(self.bus, self.id, Gio.BusNameOwnerFlags.NONE, None,
                                       lambda *args: self.quit())
        for number in (signal.SIGTERM, signal.SIGINT):
            _unix_signal(number, self.quit)
        try:
            self.loop.run()
        finally:
            for callback in self._stop:
                try:
                    callback()
                except Exception as error:  # cleanup must not hide the others
                    print("stillo: stop callback failed:", error, file=sys.stderr)

    def quit(self):
        self.loop.quit()
        return GLib.SOURCE_REMOVE

    # D-Bus plumbing.

    def _emit(self, path, interface, name, params=None):
        if self._registered:
            self.bus.emit_signal(None, path, interface, name, params)

    def _quick_changed(self):
        self._emit(QUICK_PATH, QUICK, "ItemsChanged")

    def _register(self):
        if self._results:
            self.bus.register_object(SEARCH_PATH, _interface(SEARCH), self._call, None, None)
        if self._quick:
            self.bus.register_object(QUICK_PATH, _interface(QUICK), self._call, None, None)
        if self._shortcuts:
            self.bus.register_object(SHORTCUT_PATH, _interface(SHORTCUTS), self._call, None, None)
        if self._widgets:
            self.bus.register_object(WIDGETS_PATH, _interface(WIDGETS), self._call, None, None)
        self._registered = True
        if self._indicator:
            self._register_indicator()

    def _register_indicator(self):
        if getattr(self, "_indicator_ids", None):
            return
        self._indicator_ids = [
            self.bus.register_object(ITEM_PATH, _interface(ITEM), self._call, self._property, None),
            self.bus.register_object(MENU_PATH, _interface(MENU), self._call, self._property, None)]
        # Register now and whenever the panel (the watcher) comes back, for example after a shell restart.
        Gio.bus_watch_name_on_connection(self.bus, WATCHER, Gio.BusNameWatcherFlags.NONE,
                                         lambda *args: self._announce(), None)

    def _announce(self):
        self.bus.call(WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
                      GLib.Variant("(s)", (ITEM_PATH,)), None, Gio.DBusCallFlags.NONE, 2000, None, None)

    def _property(self, connection, sender, path, interface, name):
        ind = self._indicator
        if interface == MENU:
            return {"Version": GLib.Variant("u", 3), "TextDirection": GLib.Variant("s", "ltr"),
                    "Status": GLib.Variant("s", "normal"), "IconThemePath": GLib.Variant("as", [])}.get(name)
        has_menu = bool(ind.menu)
        values = {
            "Category": GLib.Variant("s", "ApplicationStatus"), "Id": GLib.Variant("s", self.id),
            "Title": GLib.Variant("s", ind.title), "Status": GLib.Variant("s", ind._status()),
            "IconName": GLib.Variant("s", ind.icon),
            "Menu": GLib.Variant("o", MENU_PATH if has_menu else "/"),
            "ItemIsMenu": GLib.Variant("b", has_menu and ind.on_activate is None),
            "XAyatanaLabel": GLib.Variant("s", ind.label), "XAyatanaLabelGuide": GLib.Variant("s", ""),
            "ToolTip": GLib.Variant("(sa(iiay)ss)", (ind.icon, [], ind.title, ind.tooltip)),
        }
        return values.get(name)

    def _call(self, connection, sender, path, interface, method, params, invocation):
        try:
            reply = self._dispatch(interface, method, params.unpack())
        except Exception as error:
            print("stillo: %s.%s failed: %r" % (interface, method, error), file=sys.stderr)
            invocation.return_dbus_error("org.freedesktop.DBus.Error.Failed", str(error))
            return
        invocation.return_value(reply)

    def _dispatch(self, interface, method, args):
        if interface == SEARCH and method == "GetResults":
            rows = [(r.id, r.title, r.description, r.icon) for r in (self._results(list(args[0])) or [])]
            return GLib.Variant("(a(ssss))", (rows,))
        if interface == SEARCH and method == "Activate":
            self._activate_result(args[0], list(args[1]))
            return None
        if interface == QUICK:
            return self._dispatch_quick(method, args)
        if interface == WIDGETS and method == "GetWidgets":
            return GLib.Variant("(a(sa{sv}))", ([(w.id, w._variant()) for w in self._widgets],))
        if interface == WIDGETS and method == "Activate":
            widget = next((w for w in self._widgets if w.id == args[0]), None)
            if widget and widget.on_activate:
                widget.on_activate(args[1])
            return None
        if interface == SHORTCUTS and method == "Activate":
            callback = self._shortcuts.get(args[0])
            if callback:
                callback()
            return None
        if interface == ITEM:
            ind = self._indicator
            if method == "Activate" and ind.on_activate:
                ind.on_activate()
            elif method == "Scroll" and ind.on_scroll:
                ind.on_scroll(args[0], args[1])
            return None
        if interface == MENU:
            return self._dispatch_menu(method, args)
        raise ValueError("unknown method " + method)

    def _dispatch_quick(self, method, args):
        items = {item.id: item for item in self._quick}
        if method == "GetItems":
            return GLib.Variant("(a(sssb))", ([(i.id, i.label, i.icon, i.active) for i in self._quick],))
        item = items.get(args[0])
        if method == "SetActive":
            if item and item.on_toggle:
                item.on_toggle(bool(args[1]))
            return None
        if method == "GetMenu":
            subtitle, entries = (item.menu() if item and item.menu else ("", []))
            rows = [(e.id, e.label, e.icon, e.checked) for e in entries]
            return GLib.Variant("(sa(sssb))", (subtitle or "", rows))
        if method == "ActivateEntry":
            if item and item.on_entry:
                item.on_entry(args[1])
            return None
        raise ValueError("unknown method " + method)

    def _dispatch_menu(self, method, args):
        ind = self._indicator
        if method == "GetLayout":
            return GLib.Variant("(u(ia{sv}av))", (ind._revision, ind._layout()))
        if method == "GetGroupProperties":
            wanted = args[0] or [0] + list(ind._items)
            root = {"children-display": GLib.Variant("s", "submenu")}
            rows = [(n, root if n == 0 else ind._properties(ind._items[n])) for n in wanted
                    if n == 0 or n in ind._items]
            return GLib.Variant("(a(ia{sv}))", (rows,))
        if method == "GetProperty":
            row = ind._items.get(args[0])
            props = {"children-display": GLib.Variant("s", "submenu")} if args[0] == 0 else (
                ind._properties(row) if row else {})
            value = props.get(args[1])
            return GLib.Variant("(v)", (value or GLib.Variant("s", ""),))
        if method == "Event":
            self._menu_event(args[0], args[1])
            return None
        if method == "EventGroup":
            for number, event, _data, _time in args[0]:
                self._menu_event(number, event)
            return GLib.Variant("(ai)", ([],))
        if method == "AboutToShow":
            return GLib.Variant("(b)", (callable(ind.menu),))
        if method == "AboutToShowGroup":
            return GLib.Variant("(aiai)", ([0] if callable(ind.menu) else [], []))
        raise ValueError("unknown method " + method)

    def _menu_event(self, number, event):
        row = self._indicator._items.get(number)
        if event == "clicked" and row and row.on_click:
            # Answer the panel first; the callback may change the menu it is about to close.
            GLib.idle_add(lambda: (row.on_click(), GLib.SOURCE_REMOVE)[1])


def copy_text(text):
    """Put text on the clipboard with wl-copy, xclip or xsel. Returns False if none is installed."""
    if os.environ.get("WAYLAND_DISPLAY"):
        tools = [["wl-copy"], ["xclip", "-selection", "clipboard"], ["xsel", "--clipboard", "--input"]]
    else:
        tools = [["xclip", "-selection", "clipboard"], ["xsel", "--clipboard", "--input"], ["wl-copy"]]
    for tool in tools:
        if shutil.which(tool[0]):
            process = subprocess.Popen(tool, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                       stderr=subprocess.DEVNULL, start_new_session=True)
            process.stdin.write(text.encode())
            process.stdin.close()
            return True
    return False


def _unix_signal(number, callback):
    try:  # PyGObject 3.50 moved this to GLibUnix; older releases only have the GLib name
        gi.require_version("GLibUnix", "2.0")
        from gi.repository import GLibUnix
        GLibUnix.signal_add(GLib.PRIORITY_DEFAULT, number, callback)
    except (ValueError, ImportError, AttributeError):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, number, callback)
