#!/usr/bin/env python3
"""Bookmarks & SSH: an example Stillo plugin in Python, built on the stillo.py helper.

Finds your browser bookmarks (Firefox, Chromium, Chrome, Brave, Edge, Vivaldi) and the hosts in
~/.ssh/config from the overview search. Enter opens a bookmark in your default browser, or opens a
terminal with ssh to the host. Type "ssh" first to see only hosts.

Everything is read locally and nothing is written or sent anywhere. Browser files are opened read-only
(Firefox's database with SQLite's immutable mode, so a running Firefox is not disturbed) and read again
only when they change. Run `bookmarks.py --self-test` to check the parsers on sample files."""
import glob
import json
import os
import re
import sqlite3
import sys
import tempfile
import time
from urllib.parse import quote, urlsplit

HOME = os.path.expanduser("~")
FIREFOX = ["~/.mozilla/firefox/*/places.sqlite", "~/snap/firefox/common/.mozilla/firefox/*/places.sqlite",
           "~/.var/app/org.mozilla.firefox/.mozilla/firefox/*/places.sqlite",
           "~/.librewolf/*/places.sqlite", "~/.floorp/*/places.sqlite"]
CHROMIUM = ["~/.config/chromium/*/Bookmarks", "~/.config/google-chrome/*/Bookmarks",
            "~/.config/BraveSoftware/Brave-Browser/*/Bookmarks", "~/.config/microsoft-edge/*/Bookmarks",
            "~/.config/vivaldi/*/Bookmarks", "~/.var/app/com.google.Chrome/config/google-chrome/*/Bookmarks",
            "~/.var/app/org.chromium.Chromium/config/chromium/*/Bookmarks"]
SSH_CONFIG = "~/.ssh/config"


def read_firefox(path):
    """(title, url) pairs from a Firefox places.sqlite, read without locking it."""
    uri = "file:%s?immutable=1" % quote(os.path.abspath(path))
    with sqlite3.connect(uri, uri=True) as db:
        rows = db.execute("SELECT b.title, p.url FROM moz_bookmarks b JOIN moz_places p ON b.fk = p.id "
                          "WHERE b.type = 1 AND p.url NOT LIKE 'place:%'").fetchall()
    return [(title or url, url) for title, url in rows]


def read_chromium(path):
    with open(path, encoding="utf-8") as file:
        data = json.load(file)
    found = []

    def walk(node):
        if node.get("type") == "url":
            found.append((node.get("name") or node.get("url"), node.get("url")))
        for child in node.get("children", []):
            walk(child)

    for root in data.get("roots", {}).values():
        if isinstance(root, dict):
            walk(root)
    return found


def read_ssh(path, seen=None):
    """Host aliases from an OpenSSH client config, following Include. Patterns (*, ?, !) are skipped."""
    seen = seen if seen is not None else set()
    path = os.path.expanduser(path)
    if path in seen or not os.path.isfile(path):
        return []
    seen.add(path)
    hosts = []
    with open(path, encoding="utf-8", errors="replace") as file:
        for line in file:
            words = line.strip().split()
            if not words or words[0].startswith("#"):
                continue
            key = words[0].lower()
            if key == "host":
                hosts += [w for w in words[1:] if not re.search(r"[*?!]", w)]
            elif key == "include":
                for pattern in words[1:]:
                    pattern = os.path.expanduser(pattern)
                    if not os.path.isabs(pattern):
                        pattern = os.path.join(os.path.expanduser("~/.ssh"), pattern)
                    for included in sorted(glob.glob(pattern)):
                        hosts += read_ssh(included, seen)
    return hosts


def matches(words, title, url):
    text = (title + " " + url).lower()
    return all(w in text for w in words)


def rank(words, title, url):
    """Lower is better: titles that start with the words first, then shorter titles."""
    lower = title.lower()
    starts = sum(0 if lower.startswith(w) or (" " + w) in lower else 1 for w in words)
    return (starts, len(title))


def self_test():
    from unittest.mock import Mock, patch

    with tempfile.TemporaryDirectory() as tmp:
        db = os.path.join(tmp, "places.sqlite")
        with sqlite3.connect(db) as c:
            c.executescript("CREATE TABLE moz_places (id INTEGER, url TEXT);"
                            "CREATE TABLE moz_bookmarks (id INTEGER, type INTEGER, fk INTEGER, title TEXT);"
                            "INSERT INTO moz_places VALUES (1, 'https://example.org/docs'), (2, 'place:sort=8');"
                            "INSERT INTO moz_bookmarks VALUES (1, 1, 1, 'Example docs'), (2, 1, 2, 'Recent'),"
                            "(3, 2, NULL, 'Folder');")
        assert read_firefox(db) == [("Example docs", "https://example.org/docs")], read_firefox(db)
        bookmarks = os.path.join(tmp, "Bookmarks")
        with open(bookmarks, "w") as f:
            json.dump({"roots": {"bookmark_bar": {"type": "folder", "children": [
                {"type": "url", "name": "Stillo", "url": "https://stillo.test/"},
                {"type": "folder", "children": [{"type": "url", "name": "", "url": "https://deep.test/"}]}]},
                "sync_transaction_version": "1"}}, f)
        assert read_chromium(bookmarks) == [("Stillo", "https://stillo.test/"), ("https://deep.test/",
                                                                               "https://deep.test/")]
        conf = os.path.join(tmp, "config")
        with open(os.path.join(tmp, "extra"), "w") as f:
            f.write("Host included-box\n")
        with open(conf, "w") as f:
            f.write("# comment\nHost web1 web2\n  User me\nHost *.internal !x\nInclude %s/extra\n" % tmp)
        assert read_ssh(conf) == ["web1", "web2", "included-box"], read_ssh(conf)
    assert matches(["docs", "example"], "Example docs", "https://example.org")
    # A settings change must invalidate the cache even in the first five minutes of boot.
    with patch.object(time, "monotonic", return_value=12):
        plugin = Mock(settings={"firefox": False, "chromium": False, "ssh": True})
        provider = Bookmarks(plugin)
        provider.discover()
        assert provider.files
        plugin.settings["ssh"] = False
        plugin.on_settings_changed.call_args.args[0](["ssh"])
        provider.discover()
        assert not provider.files
    print("all passed")
    return 0


class Bookmarks:
    def __init__(self, plugin):
        self.plugin = plugin
        self.cache = {}       # path -> (mtime, entries)
        self.files = []
        self.found_at = None
        plugin.search(self.search, self.activate)
        plugin.on_settings_changed(lambda keys: setattr(self, "found_at", None))

    def discover(self):
        if self.found_at is not None and time.monotonic() - self.found_at < 300 and self.files:
            return
        settings = self.plugin.settings
        files = []
        if settings["firefox"]:
            files += [("firefox", p) for pattern in FIREFOX for p in glob.glob(os.path.expanduser(pattern))]
        if settings["chromium"]:
            files += [("chromium", p) for pattern in CHROMIUM for p in glob.glob(os.path.expanduser(pattern))]
        if settings["ssh"]:
            files.append(("ssh", os.path.expanduser(SSH_CONFIG)))
        self.files, self.found_at = files, time.monotonic()

    def entries(self, kind, path):
        try:
            mtime = os.stat(path).st_mtime
        except OSError:
            return []
        cached = self.cache.get(path)
        if cached and cached[0] == mtime:
            return cached[1]
        try:
            if kind == "firefox":
                found = read_firefox(path)
            elif kind == "chromium":
                found = read_chromium(path)
            else:
                found = [(host, "ssh://" + host) for host in read_ssh(path)]
        except (OSError, ValueError, sqlite3.Error) as error:
            print("bookmarks: cannot read %s: %s" % (path, error), file=sys.stderr)
            found = []
        self.cache[path] = (mtime, found)
        return found

    def search(self, terms):
        only_ssh = bool(terms) and terms[0] == "ssh"
        words = terms[1:] if only_ssh else terms
        if not only_ssh and sum(len(w) for w in words) < 2:
            return []  # one letter would match nearly everything
        self.discover()
        hits, seen = [], set()
        for kind, path in self.files:
            if only_ssh and kind != "ssh":
                continue
            for title, url in self.entries(kind, path):
                if url in seen or not matches(words, title, url):
                    continue
                seen.add(url)
                hits.append((rank(words, title, url), kind, title, url))
        hits.sort(key=lambda hit: hit[0])
        results = []
        for _, kind, title, url in hits[:5]:
            if kind == "ssh":
                results.append(stillo.Result(url, "ssh " + title, "Open a terminal connected to " + title,
                                             "utilities-terminal-symbolic"))
            else:
                host = urlsplit(url).netloc or url
                results.append(stillo.Result(url, title, "Bookmark · " + host, "user-bookmarks-symbolic"))
        return results

    def activate(self, url, terms):
        if url.startswith("ssh://"):
            if not self.plugin.run_in_terminal(["ssh", url[len("ssh://"):]]):
                self.plugin.notify("No terminal found", "Install a terminal such as Stillo Terminal.")
        else:
            self.plugin.open(url)


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    import stillo
    Bookmarks(stillo.Plugin()).plugin.run()
