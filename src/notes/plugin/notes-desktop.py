#!/usr/bin/env python3
"""Stillo Notes on the desktop: a widget of pinned and recent notes, a Quick Note widget, overview search and
the Quick Note shortcut. Reads the notes folder directly (Markdown files with a small front matter block) and
asks the stillo-notes app to open or create notes, so the app stays the only writer."""

import os
import re
import subprocess
import sys
import time
from datetime import datetime

from gi.repository import Gio, GLib

import stillo

ROOT = os.environ.get("STILLO_NOTES_DIR") or os.path.join(GLib.get_user_data_dir(), "stillo", "notes")
MARKERS = re.compile(r"^\s*(#+\s*|>\s*|[-*+]\s+(\[[ xX]\]\s*)?|\d+[.)]\s+)")


def plain(line):
    line = MARKERS.sub("", line.strip())
    return re.sub(r"(\*\*|__|~~|`|\*)", "", line).strip()


def read_note(path, folder):
    try:
        with open(path, encoding="utf-8") as f:
            data = f.read()
    except (OSError, UnicodeDecodeError):
        return None
    meta, body = {}, data
    if data.startswith("---\n"):
        end = data.find("\n---", 4)
        if end > 0:
            for line in data[4:end].splitlines():
                key, _, value = line.partition(":")
                meta[key.strip()] = value.strip()
            body = data[end + 4:].lstrip("\n")
    lines = [plain(l) for l in body.splitlines() if plain(l) and not l.startswith("```")]
    modified = meta.get("modified", "")
    try:
        stamp = datetime.fromisoformat(modified).timestamp()
    except ValueError:
        stamp = os.path.getmtime(path)
    return {
        "id": meta.get("id") or os.path.basename(path)[:-3],
        "title": lines[0] if lines else "New Note",
        "snippet": " ".join(lines[1:])[:160],
        "text": body,
        "folder": folder,
        "pinned": meta.get("pinned") == "true",
        "modified": stamp,
    }


def load_notes():
    notes = []
    if not os.path.isdir(ROOT):
        return notes
    for entry in os.scandir(ROOT):
        if entry.name.startswith("."):
            continue
        if entry.is_file() and entry.name.endswith(".md"):
            n = read_note(entry.path, "")
            if n:
                notes.append(n)
        elif entry.is_dir():
            for sub in os.scandir(entry.path):
                if sub.is_file() and sub.name.endswith(".md"):
                    n = read_note(sub.path, entry.name)
                    if n:
                        notes.append(n)
    return [n for n in notes if n["text"].strip()]


def when(stamp, now=None):
    now = now or time.time()
    t, today = datetime.fromtimestamp(stamp), datetime.fromtimestamp(now)
    if t.date() == today.date():
        return t.strftime("%H:%M")
    if (today.date() - t.date()).days == 1:
        return "Yesterday"
    if (today.date() - t.date()).days < 7:
        return t.strftime("%A")
    return t.strftime("%d/%m/%Y")


def notes_app(*args):
    try:
        subprocess.Popen(["stillo-notes", *args], start_new_session=True,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError:
        pass


def ordered(notes, pinned_first=True):
    return sorted(notes, key=lambda n: (not (pinned_first and n["pinned"]), -n["modified"]))


def self_test():
    assert plain("# Shopping") == "Shopping"
    assert plain("- [ ] **milk**") == "milk"
    assert plain("1. first") == "first"
    assert when(time.time()).count(":") == 1
    print("ok")
    return 0


def main():
    if "--self-test" in sys.argv:
        return self_test()
    plugin = stillo.Plugin()
    state = {"notes": [], "timer": 0}

    def open_widget(item_id):
        if item_id:
            notes_app("--open", item_id)
        else:
            notes_app()

    recent = plugin.widget("recent", "Notes", icon="document-edit-symbolic", size="medium",
                           sizes=["medium", "large", "wide", "extra-large"], tint="blue", on_activate=open_widget)
    quick = plugin.widget("quick", "Quick Note", icon="document-new-symbolic", size="small", sizes=["small"],
                          tint="blue", on_activate=lambda item: notes_app("--quick"))
    quick.update(headline="New Note", headline_icon="document-edit-symbolic", caption="Super+N")
    todo = plugin.widget("todo", "Quick To-Do", icon="checkbox-checked-symbolic", size="small", sizes=["small"],
                         tint="blue", on_activate=lambda item: notes_app("--quick", "--todo"))
    todo.update(headline="New To-Do List", headline_icon="checkbox-checked-symbolic", caption="Super+Shift+N")

    def refresh():
        state["timer"] = 0
        state["notes"] = load_notes()
        count = int(plugin.settings.get("count", 6))
        shown = ordered(state["notes"], plugin.settings.get("pinned-first", True))[:count]
        now = time.time()
        items = [stillo.Item(n["id"], n["title"],
                             ("Pinned · " if n["pinned"] else "") + when(n["modified"], now)
                             + ("  " + n["snippet"] if n["snippet"] else ""))
                 for n in shown]
        total = len(state["notes"])
        recent.update(items=items, caption="" if items else "No notes yet. Press Super+N to write one.",
                      footnote="%d note%s" % (total, "" if total == 1 else "s"))
        return False

    def later(*_):
        if not state["timer"]:
            state["timer"] = GLib.timeout_add(1200, refresh)

    monitors = []

    def watch():
        for m in monitors:
            m.cancel()
        monitors.clear()
        os.makedirs(ROOT, exist_ok=True)
        dirs = [ROOT] + [e.path for e in os.scandir(ROOT) if e.is_dir() and not e.name.startswith(".")]
        for d in dirs:
            m = Gio.File.new_for_path(d).monitor_directory(Gio.FileMonitorFlags.WATCH_MOVES, None)
            m.connect("changed", lambda *a: (later(), a[3] == Gio.FileMonitorEvent.CREATED and GLib.idle_add(watch)))
            monitors.append(m)
        return False

    def results(terms):
        if not terms:
            return []
        out = []
        if terms[0] in ("note", "notes"):
            words = terms[1:]
            if words and terms[0] == "note":
                out.append(stillo.Result("new:" + " ".join(words), "Save “%s” as a note" % " ".join(words),
                                         "Stillo Notes", "document-new-symbolic"))
            matches = [n for n in state["notes"] if all(w in n["text"].lower() for w in words)]
        else:
            if len(" ".join(terms)) < 3:
                return []
            matches = [n for n in state["notes"] if all(w in n["title"].lower() for w in terms)]
        for n in ordered(matches)[:5 - len(out)]:
            detail = n["folder"] + " · " if n["folder"] else ""
            out.append(stillo.Result(n["id"], n["title"], detail + (n["snippet"] or when(n["modified"])),
                                     "document-edit-symbolic"))
        return out

    def activate(result_id, terms):
        if result_id.startswith("new:"):
            # The overview keeps the user's capitalisation lost in the terms: use the words as typed, lower case.
            text = result_id[4:]
            notes_app("--new", text[:1].upper() + text[1:])
            plugin.notify("Saved to Notes", text)
        else:
            notes_app("--open", result_id)

    plugin.search(results, activate)
    plugin.shortcut("quick-note", lambda: notes_app("--quick"))
    plugin.shortcut("quick-todo", lambda: notes_app("--quick", "--todo"))
    plugin.on_settings_changed(lambda keys: refresh())
    watch()
    refresh()
    GLib.timeout_add_seconds(60, lambda: (refresh(), True)[1])  # "Today" turns into "Yesterday"
    plugin.run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
