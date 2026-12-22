#!/usr/bin/env python3
"""News: headlines from RSS and Atom feeds in a desktop widget.

Shows how a plugin offers a desktop widget only (Provides=desktop-widgets, no top-bar item): the desktop
draws the widget, the plugin fills it with plugin.widget(...).update(items=[...]) and opens a headline when
it is clicked. Feeds are fetched on a thread with a generic user agent and no cookies, and only from the
addresses in the plugin's settings.

Settings runs "news.py --find-feed ADDRESS" when a feed is added there (Check= in the manifest). ADDRESS may be
a feed or an ordinary website, whose page names its feeds."""

import email.utils
import html.parser
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET

from gi.repository import GLib

ATOM = "{http://www.w3.org/2005/Atom}"
DC = "{http://purl.org/dc/elements/1.1/}"


def text_of(node, *names):
    for name in names:
        found = node.find(name)
        if found is not None and (found.text or "").strip():
            return " ".join(found.text.split())
    return ""


def when(stamp):
    """Seconds since the epoch from an RSS (RFC 822) or Atom (ISO 8601) date, or 0."""
    stamp = (stamp or "").strip()
    if not stamp:
        return 0
    try:
        return email.utils.parsedate_to_datetime(stamp).timestamp()
    except (TypeError, ValueError, IndexError):
        pass
    try:
        from datetime import datetime
        return datetime.fromisoformat(stamp.replace("Z", "+00:00")).timestamp()
    except ValueError:
        return 0


def parse(data):
    """(feed title, [(title, link, seconds)]) from an RSS 2.0, RSS 1.0 (RDF) or Atom document."""
    root = ET.fromstring(data)
    entries = []
    if root.tag == ATOM + "feed":
        source = text_of(root, ATOM + "title")
        for entry in root.findall(ATOM + "entry"):
            link = ""
            for candidate in entry.findall(ATOM + "link"):
                if candidate.get("rel", "alternate") == "alternate":
                    link = candidate.get("href", "")
                    break
            entries.append((text_of(entry, ATOM + "title"), link,
                            when(text_of(entry, ATOM + "updated", ATOM + "published"))))
    else:
        channel = root.find("{*}channel")
        if channel is None:
            raise ValueError("not an RSS or Atom feed")
        # RSS 2.0 has no namespace and keeps the items inside the channel. RSS 1.0 has one, and its items
        # are the channel's siblings.
        space = channel.tag[:-len("channel")]
        source = text_of(channel, space + "title")
        for item in channel.findall(space + "item") + root.findall(space + "item"):
            entries.append((text_of(item, space + "title"), text_of(item, space + "link"),
                            when(text_of(item, space + "pubDate", DC + "date"))))
    return source, [e for e in entries if e[0] and e[1].startswith(("http://", "https://"))]


def ago(seconds, now=None):
    if not seconds:
        return ""
    minutes = int(((now or time.time()) - seconds) // 60)
    if minutes < 1:
        return "now"
    if minutes < 60:
        return "%d min ago" % minutes
    if minutes < 24 * 60:
        return "%d h ago" % (minutes // 60)
    return "%d d ago" % (minutes // (24 * 60))


def short_source(title):
    """"BBC News - World" -> "BBC News": the part before a dash or colon reads better beside a time."""
    for separator in (" - ", " – ", " | ", ": "):
        if separator in title:
            return title.split(separator)[0].strip()
    return title


def fetch(url):
    request = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0 (X11; Linux) Stillo-News/1.0"})
    with urllib.request.urlopen(request, timeout=15) as answer:
        return answer.read(4 * 1024 * 1024)


class FeedLinks(html.parser.HTMLParser):
    """The feeds a web page names in its <link rel="alternate"> tags: [(address, title)]."""

    def __init__(self, base):
        super().__init__()
        self.base, self.found = base, []

    def handle_starttag(self, tag, attributes):
        link = {name: value or "" for name, value in attributes}
        if tag != "link" or "alternate" not in link.get("rel", "").lower().split() or not link.get("href"):
            return
        if link.get("type", "").lower().strip() not in ("application/rss+xml", "application/atom+xml"):
            return
        address = urllib.parse.urljoin(self.base, link["href"].strip()).replace(" ", "%20")
        if address.startswith(("http://", "https://")) and address not in [a for a, _ in self.found]:
            self.found.append((address, " ".join(link.get("title", "").split())))


def feeds_in_page(data, base):
    page = FeedLinks(base)
    page.feed(data.decode("utf-8", "replace"))
    return page.found


def read_feed(url):
    """(source, entries) of the feed at url. A website's address stands for the first feed its page names."""
    data = fetch(url)
    try:
        return parse(data)
    except (ET.ParseError, ValueError):
        named = feeds_in_page(data, url)
        if not named:
            raise
        return parse(fetch(named[0][0]))


def full_address(text):
    """What was typed, as a web address: "orf.at" -> "https://orf.at"."""
    text = text.strip()
    if text.lower().startswith("feed:"):
        text = text[len("feed:"):].lstrip("/")
    return text if text.lower().startswith(("http://", "https://")) else "https://" + text


def find_feeds(text):
    """[(address, title)] of the feeds at an address: the feed itself, or the ones a website names."""
    url = full_address(text)
    data = fetch(url)
    try:
        return [(url, parse(data)[0])]
    except (ET.ParseError, ValueError):
        pass
    working = []
    for address, title in feeds_in_page(data, url)[:8]:
        try:
            working.append((address, parse(fetch(address))[0] or title))
        except Exception:  # the page names a feed that is gone or broken
            continue
    # Feeds of one site often share a title; the page's own names tell them apart.
    titles = [title for _, title in working]
    if len(set(titles)) < len(titles):
        named = dict(feeds_in_page(data, url))
        working = [(address, named.get(address) or title) for address, title in working]
    return working


def find_feed_command(text):
    """For Settings: one "address<Tab>title" line per feed, or a sentence saying what went wrong and status 1."""
    try:
        found = find_feeds(text)
    except urllib.error.HTTPError as error:
        print("The website answered with error %d." % error.code)
        return 1
    except (OSError, ValueError):  # no such host, no network, timeout, not an address
        print("That address could not be reached. Check the spelling and your connection.")
        return 1
    if not found:
        print("No news feed was found there. Try the address of the feed itself.")
        return 1
    for address, title in found:
        print("%s\t%s" % (address, " ".join(title.split())))
    return 0


def self_test():
    rss = b"""<?xml version="1.0"?><rss version="2.0"><channel><title>Example News - World</title>
      <item><title>First  story</title><link>https://example.org/1</link>
        <pubDate>Wed, 09 Dec 2026 10:00:00 GMT</pubDate></item>
      <item><title>No link</title></item></channel></rss>"""
    source, entries = parse(rss)
    assert source == "Example News - World" and short_source(source) == "Example News", source
    assert entries == [("First story", "https://example.org/1", 1796810400.0)], entries
    atom = b"""<feed xmlns="http://www.w3.org/2005/Atom"><title>Atom Feed</title>
      <entry><title>Second</title><link rel="alternate" href="https://example.org/2"/>
        <updated>2026-12-09T11:30:00Z</updated></entry></feed>"""
    source, entries = parse(atom)
    assert source == "Atom Feed" and entries[0][:2] == ("Second", "https://example.org/2"), entries
    rdf = b"""<?xml version="1.0"?><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#"
        xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns="http://purl.org/rss/1.0/">
      <channel rdf:about="https://example.org/"><title>RDF Feed</title><items><rdf:Seq/></items></channel>
      <item rdf:about="https://example.org/3"><title>Third</title><link>https://example.org/3</link>
        <dc:date>2026-12-09T11:00:00+01:00</dc:date></item></rdf:RDF>"""
    source, entries = parse(rdf)
    assert source == "RDF Feed" and entries == [("Third", "https://example.org/3", 1796810400.0)], entries
    page = b"""<html><head><link rel=stylesheet href=/a.css><link rel="alternate" type="application/rss+xml"
      title="All  news" href="/feed.xml"><link rel="alternate" hreflang="de" href="/de"></head><p>Hi<br></html>"""
    assert feeds_in_page(page, "https://example.org/x/") == [("https://example.org/feed.xml", "All news")]
    assert full_address(" orf.at ") == "https://orf.at" and full_address("feed://a.org/f") == "https://a.org/f"
    assert ago(1000, now=1000 + 90 * 60) == "1 h ago" and ago(1000, now=1030) == "now"
    assert ago(0) == ""
    print("all passed")
    return 0


class News:
    def __init__(self, plugin):
        self.plugin = plugin
        self.links = {}
        self.busy = False
        self.timer = 0
        self.card = plugin.widget("headlines", "News", icon="application-rss+xml-symbolic", size="medium",
                                  sizes=["medium", "large"], tint="red", on_activate=self.clicked)
        self.card.update(caption="Loading…")
        plugin.on_settings_changed(lambda keys: self.update())
        self.update()

    def update(self):
        if self.timer:
            GLib.source_remove(self.timer)
        minutes = max(10, int(self.plugin.settings["refresh"]))
        self.timer = GLib.timeout_add_seconds(minutes * 60, lambda: (self.update(), GLib.SOURCE_REMOVE)[1])
        feeds = [url for url in self.plugin.settings["feeds"].split() if url.startswith(("http://", "https://"))]
        if not feeds:
            self.card.update(items=[], caption="Add a feed in the plugin's settings.", footnote="")
            return
        if not self.busy:
            self.busy = True
            threading.Thread(target=self.fetch, args=(feeds,), daemon=True).start()

    def fetch(self, feeds):
        entries, problems, names = [], [], []
        for url in feeds:
            try:
                source, found = read_feed(url)
                names.append(short_source(source))
                entries += [(title, link, seconds, short_source(source)) for title, link, seconds in found]
            except Exception as error:  # network down, not a feed, server error
                problems.append(error.__class__.__name__)
        GLib.idle_add(self.done, entries, problems, names)

    def done(self, entries, problems, names):
        self.busy = False
        entries.sort(key=lambda e: e[2], reverse=True)
        entries = entries[:max(1, int(self.plugin.settings["count"]))]
        self.links = {str(n): e[1] for n, e in enumerate(entries)}
        several = len(set(names)) > 1
        items = [stillo.Item(str(n), title, " · ".join(x for x in (source if several else "", ago(seconds)) if x))
                 for n, (title, link, seconds, source) in enumerate(entries)]
        title = names[0] if len(set(names)) == 1 else "News"
        caption = "" if items else "No headlines right now" + (" (%s)" % problems[0] if problems else "")
        self.card.update(title=title, items=items, caption=caption,
                         footnote="Updated %s" % time.strftime("%H:%M") if items else "")
        return GLib.SOURCE_REMOVE

    def clicked(self, item):
        link = self.links.get(item)
        if link:
            self.plugin.open(link)
        elif not item:
            self.update()


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    if len(sys.argv) == 3 and sys.argv[1] == "--find-feed":
        sys.exit(find_feed_command(sys.argv[2]))
    import stillo
    News(stillo.Plugin()).plugin.run()
