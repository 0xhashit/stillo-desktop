#!/usr/bin/env python3
"""Clipboard History: an example Stillo plugin in Python, built on the stillo.py helper.

Remembers the text you copy, so you can bring back something you copied earlier:

- Super+V opens a small picker. Type to filter, Enter puts the entry back on the clipboard.
- The quick settings panel has a Clipboard pill with the latest entries, Pause and Clear.
- In the overview search, "clip" followed by words finds matching entries.

Privacy: history is kept in memory only. It is written to disk only if you turn on "Keep history after
logging out" in Settings > Plugins, and that file is deleted again when you turn it off. Text that a
password manager marks as secret (x-kde-passwordManagerHint) is never recorded.

Reads the clipboard with wl-paste --watch on Wayland (wl-clipboard) and with GTK on Xorg.
Run `clipboard-history.py --self-test` to check the history logic without a desktop."""
import json
import os
import shutil
import subprocess
import sys

from gi.repository import GLib

ICON = "edit-paste-symbolic"
SECRET_HINT = "x-kde-passwordManagerHint"
LARGEST = 100_000  # characters; larger copies are not recorded
STATE = os.path.join(GLib.get_user_state_dir(), "stillo", "clipboard-history.json")


class History:
    """Most recent first, without duplicates."""

    def __init__(self, size):
        self.size, self.items, self.paused = size, [], False

    def add(self, text):
        if self.paused or not text or not text.strip() or len(text) > LARGEST:
            return False
        if self.items and self.items[0] == text:
            return False
        if text in self.items:
            self.items.remove(text)
        self.items.insert(0, text)
        del self.items[self.size:]
        return True

    def resize(self, size):
        self.size = max(1, int(size))
        del self.items[self.size:]

    def find(self, words):
        words = [w.lower() for w in words if w]
        return [n for n, text in enumerate(self.items) if all(w in text.lower() for w in words)]


def preview(text, width=48):
    line = " ".join(text.split())
    return line if len(line) <= width else line[:width - 1] + "…"


def self_test():
    history = History(3)
    for text in ["a", "b", "a", "", "  ", "c", "d"]:
        history.add(text)
    assert history.items == ["d", "c", "a"], history.items
    assert history.find(["C"]) == [1]
    history.paused = True
    assert not history.add("e")
    history.resize(2)
    assert history.items == ["d", "c"]
    assert preview("x\n  y", 10) == "x y" and preview("abcdefghijk", 5) == "abcd…"
    print("all passed")
    return 0


class ClipboardHistory:
    def __init__(self, plugin):
        self.plugin = plugin
        self.history = History(plugin.settings["size"])
        self.watcher = None
        self.buffer = b""
        self.gtk = None
        self.picker = None
        if plugin.settings["remember"]:
            self.load()
        self.pill = plugin.quick_setting("history", "Clipboard", icon=ICON, active=True,
                                         menu=self.menu, on_entry=self.choose)
        plugin.search(self.search, self.activate)
        plugin.shortcut("picker", self.open_picker)
        plugin.on_settings_changed(self.settings_changed)
        plugin.on_stop(self.stop)
        self.watch()
        self.refresh()

    # Recording.

    def watch(self):
        if os.environ.get("WAYLAND_DISPLAY") and shutil.which("wl-paste"):
            # wl-paste runs the small shell command for every new selection, with the text on stdin. It
            # skips secrets and ends each entry with a NUL byte so entries can contain newlines.
            script = ('wl-paste --list-types 2>/dev/null | grep -q "^%s" && exit 0; cat; printf "\\0"' % SECRET_HINT)
            self.watcher = subprocess.Popen(["wl-paste", "--type", "text", "--watch", "sh", "-c", script],
                                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            channel = GLib.IOChannel.unix_new(self.watcher.stdout.fileno())
            GLib.io_add_watch(channel, GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.HUP, self.read)
            return
        gtk = self.load_gtk()
        display = gtk and gtk[1].Display.get_default()
        if display and display.supports_selection_notification():  # Xorg
            Gtk, Gdk = gtk
            self.clipboard = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
            self.clipboard.connect("owner-change", self.owner_changed)
            return
        self.plugin.notify("Clipboard history cannot read the clipboard",
                           "Install wl-clipboard on Wayland. On Xorg it needs GTK 3 for Python.", icon=ICON)

    def read(self, channel, condition):
        data = os.read(self.watcher.stdout.fileno(), 65536)
        if not data:
            return GLib.SOURCE_REMOVE
        self.buffer += data
        *entries, self.buffer = self.buffer.split(b"\0")
        for entry in entries:
            self.record(entry.decode("utf-8", "replace"))
        return GLib.SOURCE_CONTINUE

    def owner_changed(self, clipboard, event):
        def received(clip, text, *rest):
            # Asking for the target list asynchronously crashes some PyGObject releases; this check
            # runs a short nested loop instead.
            if text and not clip.wait_is_target_available(self.gtk[1].Atom.intern(SECRET_HINT, False)):
                self.record(text)
        clipboard.request_text(received)

    def record(self, text):
        if self.history.add(text):
            self.save()
            self.refresh()

    # Showing and choosing.

    def refresh(self):
        self.pill.update(label="Clipboard", active=not self.history.paused)

    def menu(self):
        items = self.history.items
        if self.history.paused:
            subtitle = "Paused"
        else:
            subtitle = "%d item%s" % (len(items), "" if len(items) == 1 else "s") if items else "Empty"
        entries = [stillo.Entry(str(n), preview(text), "edit-copy-symbolic") for n, text in enumerate(items[:10])]
        entries.append(stillo.Entry("pause", "Pause recording", "media-playback-pause-symbolic", self.history.paused))
        if items:
            entries.append(stillo.Entry("clear", "Clear history", "edit-clear-all-symbolic"))
        return subtitle, entries

    def choose(self, entry):
        if entry == "pause":
            self.history.paused = not self.history.paused
        elif entry == "clear":
            self.history.items.clear()
            self.save()
        elif entry.isdigit() and int(entry) < len(self.history.items):
            self.paste(self.history.items[int(entry)])
        self.refresh()

    def paste(self, text):
        self.history.add(text)  # move it to the top
        if not self.plugin.copy(text):
            gtk = self.load_gtk()
            if gtk:
                clip = gtk[0].Clipboard.get(gtk[1].SELECTION_CLIPBOARD)
                clip.set_text(text, -1)
                clip.store()
            else:
                self.plugin.notify("Could not copy", "Install wl-clipboard (Wayland) or xclip (Xorg).", icon=ICON)
        self.save()
        self.refresh()

    def search(self, terms):
        if not terms or terms[0] not in ("clip", "clipboard", "paste"):
            return []  # only on request, so copied text never shows up in ordinary searches
        found = self.history.find(terms[1:])[:5]
        return [stillo.Result(str(n), preview(self.history.items[n], 60), "Clipboard history · Enter copies it", ICON)
                for n in found]

    def activate(self, result, terms):
        if result.isdigit() and int(result) < len(self.history.items):
            self.paste(self.history.items[int(result)])

    def load_gtk(self):
        if self.gtk is None:
            try:
                import gi
                gi.require_version("Gtk", "3.0")
                gi.require_version("Gdk", "3.0")
                from gi.repository import GLib
                GLib.set_prgname("Clipboard History")  # the top bar shows it; GTK reads it when it loads
                from gi.repository import Gdk, Gtk
                self.gtk = (Gtk, Gdk) if Gtk.init_check(None)[0] else False
            except (ImportError, ValueError):
                self.gtk = False
        return self.gtk

    def open_picker(self):
        gtk = self.load_gtk()
        if not gtk:
            self.plugin.notify("Clipboard history", "The picker needs GTK 3 for Python.", icon=ICON)
            return
        if self.picker:
            self.picker.present()
            return
        Gtk, Gdk = gtk
        window = Gtk.Window(title="Clipboard History")
        window.set_default_size(460, 420)
        window.set_position(Gtk.WindowPosition.CENTER)
        window.set_keep_above(True)
        window.set_type_hint(Gdk.WindowTypeHint.DIALOG)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8, margin=12)
        entry = Gtk.SearchEntry(placeholder_text="Filter clipboard history")
        rows = Gtk.ListBox()
        rows.set_activate_on_single_click(True)
        scroller = Gtk.ScrolledWindow(vexpand=True)
        scroller.add(rows)
        hint = Gtk.Label(label="Enter copies the selected entry. Then paste with Ctrl+V.", xalign=0)
        hint.get_style_context().add_class("dim-label")
        box.pack_start(entry, False, False, 0)
        box.pack_start(scroller, True, True, 0)
        box.pack_start(hint, False, False, 0)
        window.add(box)

        def fill(*args):
            for child in rows.get_children():
                rows.remove(child)
            for n in self.history.find(entry.get_text().split()):
                label = Gtk.Label(label=preview(self.history.items[n], 70), xalign=0, margin=8)
                label.set_ellipsize(3)  # Pango.EllipsizeMode.END
                row = Gtk.ListBoxRow()
                row.add(label)
                row.text = self.history.items[n]
                rows.add(row)
            if not rows.get_children():
                rows.add(Gtk.Label(label="Nothing copied yet" if not self.history.items else "No match", margin=16))
            rows.show_all()
            first = rows.get_row_at_index(0)
            if first and hasattr(first, "text"):
                rows.select_row(first)

        def choose(listbox, row):
            if row is not None and hasattr(row, "text"):
                self.paste(row.text)
                window.destroy()

        def key(widget, event):
            if event.keyval == Gdk.KEY_Escape:
                window.destroy()
                return True
            if event.keyval in (Gdk.KEY_Down, Gdk.KEY_Up) and widget is entry:
                rows.grab_focus()
                return False
            return False

        entry.connect("search-changed", fill)
        entry.connect("activate", lambda e: choose(rows, rows.get_selected_row()))
        rows.connect("row-activated", choose)
        window.connect("key-press-event", key)
        window.connect("destroy", lambda w: setattr(self, "picker", None))
        fill()
        window.show_all()
        window.present()
        self.picker = window

    # Settings and storage.

    def settings_changed(self, keys):
        settings = self.plugin.settings
        if "size" in keys:
            self.history.resize(settings["size"])
            self.refresh()
        if "remember" in keys:
            if settings["remember"]:
                self.save()
            else:
                self.forget()

    def load(self):
        try:
            with open(STATE, encoding="utf-8") as stored:
                items = json.load(stored)
            self.history.items = [str(text) for text in items if isinstance(text, str)][:self.history.size]
        except (OSError, ValueError):
            pass

    def save(self):
        if not self.plugin.settings["remember"]:
            return
        os.makedirs(os.path.dirname(STATE), mode=0o700, exist_ok=True)
        temporary = STATE + ".new"
        descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as out:
            json.dump(self.history.items, out)
        os.replace(temporary, STATE)

    def forget(self):
        try:
            os.remove(STATE)
        except FileNotFoundError:
            pass

    def stop(self):
        if self.watcher and self.watcher.poll() is None:
            self.watcher.terminate()


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    import stillo
    ClipboardHistory(stillo.Plugin()).plugin.run()
