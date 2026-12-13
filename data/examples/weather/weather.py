#!/usr/bin/env python3
"""Weather: an example Stillo plugin in Python, built on the stillo.py helper.

Shows the temperature and conditions for a city of your choice in the top bar, with a three-day forecast
in its menu, and answers "weather" in the overview search. Data comes from Open-Meteo
(https://open-meteo.com), which needs no account or key.

Privacy: the plugin never looks up where you are. It sends the city name you typed in Settings >
Plugins to Open-Meteo's geocoder once, then only the city's coordinates, rounded to about a kilometre,
to fetch the forecast. Requests carry no cookies and a generic user agent.

Shows how to do network work off the main loop (a thread plus GLib.idle_add), keep a top-bar item up
to date, and send the user to the plugin's settings. Run `weather.py --self-test` to check the parsing."""
import json
import sys
import threading
import time
import urllib.parse
import urllib.request

from gi.repository import GLib

GEOCODER = "https://geocoding-api.open-meteo.com/v1/search"
FORECAST = "https://api.open-meteo.com/v1/forecast"
AGENT = "Stillo-Weather/1"

# WMO weather codes as Open-Meteo reports them: (words, icon name without the -symbolic suffix)
CODES = [((0,), "Clear", "weather-clear"), ((1,), "Mainly clear", "weather-few-clouds"),
         ((2,), "Partly cloudy", "weather-few-clouds"), ((3,), "Overcast", "weather-overcast"),
         ((45, 48), "Fog", "weather-fog"), ((51, 53, 55, 56, 57), "Drizzle", "weather-showers-scattered"),
         ((61, 63, 65, 66, 67), "Rain", "weather-showers"), ((71, 73, 75, 77), "Snow", "weather-snow"),
         ((80, 81, 82), "Rain showers", "weather-showers-scattered"), ((85, 86), "Snow showers", "weather-snow"),
         ((95, 96, 99), "Thunderstorm", "weather-storm")]


def condition(code, night=False):
    for codes, words, icon in CODES:
        if code in codes:
            if night and icon in ("weather-clear", "weather-few-clouds"):
                icon += "-night"
            return words, icon + "-symbolic"
    return "Unknown", "weather-severe-alert-symbolic"


def get_json(url, params):
    request = urllib.request.Request(url + "?" + urllib.parse.urlencode(params), headers={"User-Agent": AGENT})
    with urllib.request.urlopen(request, timeout=15) as response:
        return json.load(response)


def locate(city):
    """(name, latitude, longitude) for a city name, or None."""
    data = get_json(GEOCODER, {"name": city, "count": 1, "language": "en", "format": "json"})
    if not data.get("results"):
        return None
    place = data["results"][0]
    name = ", ".join(part for part in (place.get("name"), place.get("country_code")) if part)
    return name, round(place["latitude"], 2), round(place["longitude"], 2)


def forecast(latitude, longitude, imperial):
    params = {"latitude": latitude, "longitude": longitude, "timezone": "auto", "forecast_days": 3,
              "current": "temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,"
                         "wind_speed_10m,is_day",
              "daily": "weather_code,temperature_2m_max,temperature_2m_min"}
    if imperial:
        params.update(temperature_unit="fahrenheit", wind_speed_unit="mph")
    return get_json(FORECAST, params)


def summarize(data, imperial):
    """Turn an Open-Meteo answer into what the plugin shows."""
    now = data["current"]
    words, icon = condition(now["weather_code"], night=not now.get("is_day", 1))
    wind = "mph" if imperial else "km/h"
    days = []
    daily = data.get("daily", {})
    for n, day in enumerate(daily.get("time", [])[:3]):
        label = ("Today", "Tomorrow")[n] if n < 2 else time.strftime("%A", time.strptime(day, "%Y-%m-%d"))
        day_words, day_icon = condition(daily["weather_code"][n])
        days.append((label, day_words, day_icon, round(daily["temperature_2m_max"][n]),
                     round(daily["temperature_2m_min"][n])))
    return {"temperature": "%d°" % round(now["temperature_2m"]), "words": words, "icon": icon,
            "detail": "Feels like %d°, wind %d %s, humidity %d%%" % (
                round(now["apparent_temperature"]), round(now["wind_speed_10m"]), wind,
                round(now["relative_humidity_2m"])),
            "days": days}


def short_day(n, label):
    """"Today", then weekday abbreviations, which fit a small widget."""
    if n == 0:
        return label
    return time.strftime("%a", time.localtime(time.time() + n * 86400))


def self_test():
    sample = {"current": {"temperature_2m": 11.6, "apparent_temperature": 9.2, "relative_humidity_2m": 71,
                          "weather_code": 2, "wind_speed_10m": 12.4, "is_day": 0},
              "daily": {"time": ["2026-12-09", "2026-12-10", "2026-12-11"], "weather_code": [2, 61, 71],
                        "temperature_2m_max": [12.1, 9.5, 2.2], "temperature_2m_min": [4.4, 3.1, -1.6]}}
    s = summarize(sample, False)
    assert s["temperature"] == "12°" and s["words"] == "Partly cloudy", s
    assert s["icon"] == "weather-few-clouds-night-symbolic", s["icon"]
    assert s["detail"] == "Feels like 9°, wind 12 km/h, humidity 71%", s["detail"]
    assert s["days"][1] == ("Tomorrow", "Rain", "weather-showers-symbolic", 10, 3), s["days"][1]
    assert s["days"][2][0] == "Friday" and s["days"][2][4] == -2, s["days"][2]
    assert condition(99) == ("Thunderstorm", "weather-storm-symbolic")
    print("all passed")
    return 0


class Weather:
    def __init__(self, plugin):
        self.plugin = plugin
        self.place = None    # (name, latitude, longitude) for the configured city
        self.place_for = None
        self.state = None    # summarize() output
        self.problem = None
        self.busy = False
        self.timer = 0
        self.top = plugin.indicator("weather-few-clouds-symbolic", title="Weather", menu=self.menu)
        # The same forecast as a desktop widget. Settings > Widgets chooses the top bar, the desktop or both.
        self.card = plugin.widget("now", "Weather", icon="mark-location-symbolic", size="small",
                                  sizes=["small", "medium"], tint="blue", on_activate=self.widget_clicked)
        plugin.search(self.search, self.activate)
        plugin.on_settings_changed(lambda keys: self.update(force=True))
        self.update()

    # Fetching, on a thread so the desktop never waits for the network.

    def update(self, force=False):
        if self.timer:
            GLib.source_remove(self.timer)
        minutes = max(15, int(self.plugin.settings["refresh"]))
        self.timer = GLib.timeout_add_seconds(minutes * 60, lambda: (self.update(), GLib.SOURCE_REMOVE)[1])
        city = self.plugin.settings["city"].strip()
        if not city:
            self.state, self.problem = None, "Choose a city in the plugin's settings"
            self.show()
            return
        if self.busy:
            return
        self.busy = True
        imperial = self.plugin.settings["units"] == "imperial"
        threading.Thread(target=self.fetch, args=(city, imperial, force), daemon=True).start()

    def fetch(self, city, imperial, force):
        try:
            if force or self.place_for != city or not self.place:
                place = locate(city)
                if not place:
                    GLib.idle_add(self.done, None, None, "No place called “%s” was found" % city, city)
                    return
            else:
                place = self.place
            data = summarize(forecast(place[1], place[2], imperial), imperial)
            GLib.idle_add(self.done, place, data, None, city)
        except Exception as error:  # network down, server error, unexpected answer
            GLib.idle_add(self.done, None, None, "Weather is unavailable right now (%s)" % error.__class__.__name__,
                          city)

    def done(self, place, data, problem, city):
        self.busy = False
        if place:
            self.place, self.place_for = place, city
        if data:
            self.state = data
        self.problem = problem
        self.show()
        return GLib.SOURCE_REMOVE

    # Showing it.

    def show(self):
        if self.state:
            self.top.set_icon(self.state["icon"])
            self.top.set_label(self.state["temperature"])
            self.top.set_tooltip("%s: %s, %s" % (self.place[0], self.state["words"], self.state["temperature"]))
        else:
            self.top.set_icon("weather-severe-alert-symbolic" if self.problem else "weather-few-clouds-symbolic")
            self.top.set_label("")
            self.top.set_tooltip(self.problem or "Weather")
        self.top.refresh_menu()
        if self.state:
            self.card.update(title=self.place[0], headline=self.state["temperature"],
                             headline_icon=self.state["icon"], caption=self.state["words"],
                             rows=[stillo.Row(short_day(n, label), "%d° / %d°" % (high, low), icon)
                                   for n, (label, words, icon, high, low) in enumerate(self.state["days"])],
                             footnote="")
        else:
            self.card.update(title="Weather", headline="", headline_icon="", rows=[],
                             caption=self.problem or "Loading…")

    def widget_clicked(self, item):
        if self.state:
            self.update(force=True)
        else:
            self.plugin.open_settings()

    def menu(self):
        MenuItem = stillo.MenuItem
        rows = []
        if self.state:
            rows.append(MenuItem("%s · %s %s" % (self.place[0], self.state["words"], self.state["temperature"]),
                                 enabled=False, icon=self.state["icon"]))
            rows.append(MenuItem(self.state["detail"], enabled=False))
            rows.append(MenuItem.divider())
            for label, words, icon, high, low in self.state["days"]:
                rows.append(MenuItem("%s   %d° / %d°   %s" % (label, high, low, words), enabled=False, icon=icon))
            rows.append(MenuItem.divider())
        if self.problem:
            rows.append(MenuItem(self.problem, enabled=False))
        rows.append(MenuItem("Refresh", on_click=lambda: self.update(force=True), icon="view-refresh-symbolic"))
        rows.append(MenuItem("Weather settings…", on_click=self.plugin.open_settings,
                             icon="preferences-system-symbolic"))
        return rows

    def search(self, terms):
        if not terms or not "weather".startswith(terms[0]) or len(terms[0]) < 3:
            return []
        if self.state:
            return [stillo.Result("now", "%s %s in %s" % (self.state["temperature"], self.state["words"].lower(),
                                                         self.place[0]), self.state["detail"], self.state["icon"])]
        return [stillo.Result("settings", "Weather", self.problem or "Loading…", "weather-few-clouds-symbolic")]

    def activate(self, result, terms):
        if result == "settings":
            self.plugin.open_settings()
        else:
            self.update(force=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    import stillo
    Weather(stillo.Plugin()).plugin.run()
