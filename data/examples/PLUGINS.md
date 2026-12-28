# Writing Stillo plugins

A Stillo plugin is a small program that adds something to the desktop: results in the overview search, a pill in the quick settings panel, a keyboard shortcut, an item with a menu in the top bar, a widget on the desktop, or all of these. Plugins can be written in Python, JavaScript or any language that can use D-Bus. Each one runs as its own process, so a plugin that crashes never takes the desktop with it. Users turn plugins on and off, and change their settings, in **Settings → Plugins**.

This guide starts with a working plugin in ten lines, then covers the helper libraries, the manifest, testing and publishing. The complete D-Bus contract is at the end, for plugins that do not use a helper library.

- [What a plugin can do](#what-a-plugin-can-do)
- [The example plugins](#the-example-plugins)
- [Your first plugin](#your-first-plugin)
- [The manifest](#the-manifest)
- [Helper library reference](#helper-library-reference)
- [Developing and testing](#developing-and-testing)
- [Sharing a plugin](#sharing-a-plugin)
- [D-Bus contract (plugin API v1)](#d-bus-contract-plugin-api-v1)
- [Lifecycle and trust](#lifecycle-and-trust)
- [Upgrade compatibility](#upgrade-compatibility)

## What a plugin can do

| Contribution | Where the user sees it | Manifest |
|---|---|---|
| Search results | The overview search, under **From plugins**. Up to five results per plugin. | `Provides=search` |
| Quick setting | A pill in the top bar's quick settings panel. A click switches it, or opens a submenu of choices. | `Provides=quick-settings` |
| Shortcut | A key combination, such as Super+V or a media key, that runs an action. | `Provides=shortcuts` and a `[Shortcut <action>]` group |
| Top-bar item | An icon, optional text and a menu in the top bar (a StatusNotifierItem). | Nothing needed. `top-bar` in `Provides` labels it in Settings. |
| Desktop widget | A card on the desktop background, behind every window, drawn by the desktop in its own style. | `Provides=desktop-widgets` |
| Settings | A form on the plugin's page in Settings → Plugins. | `[Setting <key>]` groups |
| Notifications | Ordinary desktop notifications, and the Do Not Disturb switch. | Nothing needed |

## The example plugins

Stillo ships ten plugins that double as examples, plus the built-in Resource Monitor written in C. They are installed but stay off until enabled in Settings → Plugins. The sources are in `data/examples/` (and `src/plugins/github-accounts/`) in the Stillo source tree.

| Plugin | Language | Shows how to |
|---|---|---|
| **Calculator** (`calculator/`) | JavaScript | Answer searches (`2^10`, `12 km in mi`, `12 eur in usd`), copy to the clipboard, fetch data with libsoup, use number and switch settings. |
| **Clipboard History** (`clipboard-history/`) | Python | Use search, a quick setting with a submenu and a shortcut (Super+V) together, open a small GTK window, ask before writing anything to disk. |
| **Focus Timer** (`focus-timer/`) | JavaScript | Keep a top-bar label and menu up to date, add a quick setting and a shortcut, and use Do Not Disturb. |
| **Media Controls** (`media-controls/`) | Python | Follow other D-Bus services (MPRIS players), bind media keys, show an optional top-bar item. |
| **Emoji & Symbols** (`emoji/`) | JavaScript | Ship a data file and answer searches quickly from memory. |
| **Bookmarks & SSH** (`bookmarks/`) | Python | Read other programs' files safely (SQLite, JSON, `~/.ssh/config`), open web addresses and terminals. |
| **Weather** (`weather/`) | Python | Do network work on a thread, keep a top-bar item and a desktop widget current, send the user to the plugin's settings, respect privacy. |
| **News** (`news/`) | Python | Offer a desktop widget only: headlines from RSS and Atom feeds that open when clicked. Edit a list in Settings and check each entry first (`List` and `Check`). |
| **Keep Awake** (`keep-awake.py`) | Python | Use search, quick settings and shortcuts with plain PyGObject, without the helper library, and read settings straight from the key file. |
| **World Clock** (`world-clock.js`) | JavaScript | Make a top-bar item with GTK and AyatanaAppIndicator instead of the helper library, and use only the helper's `Settings` class. |
| **Resource Monitor** (`src/plugins/monitor.c`) | C | Read settings with `stillo-plugin.h`, show one top-bar item per value, keep its menu in step with Settings, export a desktop widget with plain GDBus. |

Every example built on a helper library has a `--self-test` option that checks its own logic without a desktop, for example `./calculator.js --self-test`.

## Your first plugin

### In Python

Save this as `hello.py`:

```python
#!/usr/bin/env python3
import stillo

plugin = stillo.Plugin()

def search(terms):
    if terms and "hello".startswith(terms[0]):
        return [stillo.Result("wave", "Say hello", "From my first plugin", "face-smile-symbolic")]
    return []

plugin.search(search, lambda result, terms: plugin.notify("Hello!", "Nice to meet you."))
plugin.run()
```

### In JavaScript

Save this as `hello.js`:

```js
#!/usr/bin/env gjs
const Stillo = imports.stillo;
const plugin = new Stillo.Plugin();

plugin.search(
    terms => terms.length && 'hello'.startsWith(terms[0])
        ? [new Stillo.Result('wave', 'Say hello', 'From my first plugin', 'face-smile-symbolic')] : [],
    () => plugin.notify('Hello!', 'Nice to meet you.'));
plugin.run();
```

### The manifest

Next to the program, save `org.example.Hello.plugin`. The file name must be the plugin's ID followed by `.plugin`.

```ini
[Stillo Plugin]
ApiVersion=1
Id=org.example.Hello
Name=Hello
Description=Says hello from the overview search.
Icon=face-smile-symbolic
Exec=./hello.py
TryExec=python3
Provides=search
```

For the JavaScript version, use `Exec=./hello.js` and `TryExec=gjs`.

### Install and try it

```sh
plugin_dir="${XDG_DATA_HOME:-$HOME/.local/share}/stillo/plugins"
mkdir -p "$plugin_dir"
install -m 755 hello.py "$plugin_dir/"
install -m 644 org.example.Hello.plugin "$plugin_dir/"
```

Open Settings → Plugins. **Hello** is already listed, because the desktop watches the folder. Turn it on, press Super and type `hel`. The result appears under **From plugins**, and Enter shows the notification.

The desktop puts the helper libraries on the plugin's `PYTHONPATH` and `GJS_PATH`, so `import stillo` and `imports.stillo` work without installing anything else. Python plugins need PyGObject (`python-gobject` on Arch, `python3-gi` on Debian and Ubuntu). JavaScript plugins need GJS.

## The manifest

The manifest is a key file. The `[Stillo Plugin]` group describes the plugin. Optional groups add shortcuts and settings.

| Key | Required | Meaning |
|---|---|---|
| `ApiVersion` | yes | `1`. Manifests for other versions are skipped with an explanation in Settings. |
| `Id` | yes | A reverse-domain name such as `org.example.Hello`. The plugin owns this name on the session bus, and the file name must be `<Id>.plugin`. |
| `Name` | yes | Shown in Settings. Can be translated (`Name[de]=…`). |
| `Exec` | yes | The program and its arguments, with shell-style quoting. `./` means the manifest's folder, which is also the working directory. |
| `Description` | no | One or two sentences for Settings. Translatable. |
| `Icon` | no | A symbolic icon name from the icon theme, such as `weather-few-clouds-symbolic`. |
| `TryExec` | no | A program that must be installed, such as `python3` or `gjs`. When it is missing, Settings says so instead of starting the plugin. |
| `Provides` | no | Semicolon-separated: `search`, `quick-settings`, `shortcuts`, `desktop-widgets`, and `top-bar` (a label for Settings, and with `desktop-widgets` it lets the user choose where the plugin shows). Unknown words are ignored. |

### Shortcuts

Each `[Shortcut <action>]` group declares one action. The action ID uses letters, digits, `-` and `_`.

```ini
[Shortcut picker]
Name=Open clipboard history
Binding=<Super>v
```

`Binding` is a suggestion in GTK accelerator form (`<Super><Shift>f`, `XF86AudioPlay`). Built-in shortcuts always win a conflict, and a conflicting plugin binding is ignored. Users can replace or turn off a binding with `org.stillo.desktop.keybindings plugin-shortcut-overrides`, a map from `<plugin-id>/<action>` to an accelerator (empty turns it off). Settings → Plugins shows the keys in effect on the plugin's page.

### Settings

Each `[Setting <key>]` group becomes a row on the plugin's page in Settings → Plugins.

```ini
[Setting units]
Type=choice
Name=Units
Description=Shown under the name.
Choices=metric:Celsius and km/h;imperial:Fahrenheit and mph
Default=metric

[Setting refresh]
Type=number
Name=Update every
Default=30
Min=15
Max=180
Step=15
Unit=minutes
```

| Key | Meaning |
|---|---|
| `Type` | `boolean` (a switch), `choice` (a drop-down), `number` (a spin button) or `text` (an entry). |
| `Name` | The row's label. Required and translatable. |
| `Description` | A line of help under the label. Translatable. |
| `Default` | The value until the user changes it: `true` or `false`, a choice's value, a number, or text. |
| `Choices` | For `choice`: `value:Label` pairs separated by `;`. A value without a label is shown as written. |
| `Min`, `Max`, `Step`, `Unit` | For `number`: the range, the step of the arrows, and a word shown after the box. |
| `Group` | Puts the row in a titled group of its own, such as `Notifications`. Rows with the same `Group` share it, in manifest order; rows without one go under **Settings**. Translatable. |
| `Placeholder` | For `text`: grey text shown while the box is empty, such as `All repositories`. Translatable. |
| `List` | For `text`: `true` shows the value as a list, one row per word with a remove button, and a box to add another. The value stays one line of words separated by spaces. Desktops without this key show an ordinary text box. |
| `Check` | For a `List`: arguments for your `Exec` program, such as `--find-feed`. Settings runs it with what the user typed as the last argument before adding anything. |

A `Check` program prints one `value<Tab>name` line for each match and exits with status 0. One match is added at once, several are offered to choose from, and the name is shown in the list. To refuse, it prints a sentence for the user and exits with another status. It runs in the manifest's directory without the helper library's environment, and only while the plugin is turned on. While the plugin is off, what is typed is added as it is, so the plugin must still cope with unchecked values. The News example turns a website's address into its feed this way.

Settings saves the values in `~/.config/stillo/plugins/<Id>.ini`, under `[Settings]`. The desktop passes that path in `STILLO_PLUGIN_SETTINGS`. The helper libraries read it, fill in defaults from the manifest, convert the values to the declared type and watch the file, so a plugin sees changes immediately. A **Reset** row on the plugin's page deletes the file.

## Helper library reference

Both libraries offer the same features under the same names, in each language's style (`quick_setting` in Python, `quickSetting` in JavaScript). Callbacks run on the GLib main loop. Do slow work, such as network requests, on a thread or with asynchronous APIs, and answer searches within 0.45 seconds.

### Starting

| Python | JavaScript | Meaning |
|---|---|---|
| `plugin = stillo.Plugin()` | `const plugin = new Stillo.Plugin()` | Reads the plugin ID, name and settings, and connects to the session bus. |
| `plugin.run()` | `plugin.run()` | Publishes everything, owns the plugin ID on the bus and runs until the desktop stops the plugin. |
| `plugin.on_stop(fn)` | `plugin.onStop(fn)` | `fn()` runs just before the plugin exits. Use it to stop helper processes. |
| `plugin.id`, `plugin.name`, `plugin.bus` | same | The plugin ID, its name from the manifest, and the Gio session bus connection. |

### Search

```python
plugin.search(results, activate)
```

`results(terms)` returns a list of `stillo.Result(id, title, description, icon)`. Terms are the user's words, folded to lower case. `activate(result_id, terms)` runs when the user chooses a result. Only answer when the words are meant for you, so the overview stays tidy: the examples use a keyword (`clip …`), a prefix (`:smile`) or a pattern (a sum).

### Quick settings

```python
pill = plugin.quick_setting("focus", "Focus", icon="alarm-symbolic", active=False,
                            on_toggle=None, menu=None, on_entry=None)
pill.update(label="Focus", icon="alarm-symbolic", active=True)
```

Without `menu`, a click calls `on_toggle(new_state)`. With `menu`, a function returning `(subtitle, [stillo.Entry(id, label, icon, checked)])`, a click opens a submenu, the subtitle shows under the pill's label, and choosing an entry calls `on_entry(entry_id)`. Call `update()` whenever the state changes, and the panel follows. In JavaScript, options go in an object: `plugin.quickSetting('focus', 'Focus', {icon, active, onToggle, menu, onEntry})`, and entries are `new Stillo.Entry(id, label, {icon, checked})`.

### Shortcuts

```python
plugin.shortcut("picker", open_picker)
```

Runs `open_picker()` when the keys of the manifest's `[Shortcut picker]` group are pressed.

### Top-bar item

```python
top = plugin.indicator("weather-few-clouds-symbolic", label="12°", title="Weather",
                       menu=build_menu, on_activate=None, on_scroll=None)
top.set_label("13°"); top.set_icon(...); top.set_tooltip(...); top.set_visible(False)
top.refresh_menu()
```

`menu` is a list of `stillo.MenuItem(label, on_click=None, checked=None, radio=False, enabled=True, icon="", icon_data=None)`, or a function that returns one. `icon_data` is PNG bytes for a picture of the plugin's own, such as a coloured mark, and wins over the icon name. The item's own `icon` may also be an absolute path to an image file. A function is called each time the menu opens. `stillo.MenuItem.divider()` is a separator. With a menu and no `on_activate`, a click opens the menu. With `on_activate`, a click runs it and right-click opens the menu. `on_scroll(delta, orientation)` handles the mouse wheel. Call `refresh_menu()` after something shown in a fixed menu changes. In JavaScript: `plugin.indicator(icon, {label, title, menu, onActivate, onScroll})`, `new Stillo.MenuItem(label, {onClick, checked, radio, enabled, icon, iconData})`, and `setLabel`, `setIcon`, `setTooltip`, `setVisible`, `refreshMenu`.

This is a standard StatusNotifierItem with a `com.canonical.dbusmenu` menu, implemented in the library, so it needs neither GTK nor AyatanaAppIndicator.

### Desktop widget

```python
card = plugin.widget("now", "Weather", icon="mark-location-symbolic", size="small",
                     sizes=["small", "medium"], tint="blue", on_activate=None)
card.update(headline="12°", headline_icon="weather-few-clouds-symbolic", caption="Partly cloudy",
            rows=[stillo.Row("Today", "14° / 6°", icon="weather-clear-symbolic")])
```

The desktop draws the widget on frosted glass over the wallpaper, in the Stillo font and colours, so a plugin only says what to show. Every field of `update()` is optional, and the desktop leaves out what does not fit the size the user chose:

| Field | Shows |
|---|---|
| `title`, `icon` | The header line. The icon takes the widget's `tint`: blue, indigo, purple, pink, red, orange, yellow, green, teal or graphite. |
| `headline`, `headline_icon`, `caption` | Large text such as a temperature, a picture beside it and a line under it. In a medium widget with rows or items, they sit side by side. |
| `gauges` | `stillo.Gauge(label, value, fraction)`: a ring filled to `fraction` (0 to 1), with the value inside and the label under it. A fraction of -1 shows the value without a ring. |
| `chart`, `chart_label` | Numbers from 0 to 1, oldest first, drawn as a soft line and area. Medium and large widgets. |
| `rows` | `stillo.Row(label, value, icon="", id="")`: a label on the left and its value on the right. A row with an `id` is clickable like an item, with the same hover highlight, and its id comes back to `on_activate`. |
| `items` | `stillo.Item(id, title, detail="")`: clickable entries, such as headlines. Their titles get two lines in a large widget. |
| `sections` | `stillo.Section(title, items, badge="")`: titled groups of items, such as "Pull requests" and "Review requests", with an optional badge such as a count. A wide widget shows them side by side in columns; an empty section says "Nothing here". |
| `footnote` | Small text at the right of the header, such as "Updated 09:24". |

Sizes are `small` (one grid cell), `medium` (two cells wide), `large` (two by two), `wide` (four cells wide) and `extra-large` (four by two). A wide or extra-large widget with a headline, gauges, chart or rows and also items or sections puts the first on the left and the list on the right, which suits an overview with a lot to show. `size` is the plugin's suggestion and `sizes` lists the ones the user may pick in Settings or with a right click on the widget. `on_activate(item_id)` runs on a click, with the item's ID or `""` for the widget itself. In JavaScript: `plugin.widget(id, title, {icon, size, sizes, tint, onActivate})`, `widget.update({headline, headlineIcon, caption, gauges, rows, items, sections, chart, chartLabel, footnote})`, `new Stillo.Gauge(label, value, fraction)`, `new Stillo.Row(label, value, {icon, id})` `new Stillo.Item(id, title, detail)` and `new Stillo.Section(title, items, {badge})`.

Users manage widgets in **Settings → Widgets**: whether they show, the corner they line up from, and for each plugin its widgets' sizes. They drag widgets on the desktop to move them, also onto another display, where a widget keeps its place; while that display is unplugged its widgets wait on the main display. Dragging a widget's edge or corner resizes it to any number of grid cells, also past the sizes it offers, so a widget should fill whatever room it gets: a taller widget shows more items, a wider one more columns. Widgets snap to a grid whose spacing the user picks in Settings, and while one is moved or resized a faint grid and an outline show where it lands. They can lock them in place from the desktop's right-click menu or Settings. A plugin that also has a top-bar item (`Provides=top-bar;desktop-widgets`) shows in the top bar until the user picks **Desktop** or **Both** under **Show in**; the desktop then hides the top-bar items or the widgets that are not wanted, so the plugin itself does not need to know. Weather and the Resource Monitor work this way; News shows on the desktop only.

### Settings

```python
plugin.settings["city"]                 # typed: bool, int/float or str
plugin.settings.get("city", "")
plugin.on_settings_changed(lambda keys: ...)
plugin.open_settings()                  # Settings → Plugins → this plugin
```

JavaScript: `plugin.settings.get('city')`, `plugin.onSettingsChanged(keys => …)`, `plugin.openSettings()`.

The settings object also works on its own, for a program that does not use `Plugin`: `new Stillo.Settings(id)` in JavaScript (see World Clock), with `get`, `set` and `onChanged(callback)`.

### Settings in C

`stillo-plugin.h` in the helper folder (`/usr/share/stillo/plugin-sdk`) gives C plugins the same settings. It is header only and needs GLib and GIO:

```c
#include <stillo-plugin.h>   /* cc -I/usr/share/stillo/plugin-sdk … $(pkg-config --cflags --libs gio-2.0) */

StilloSettings *settings = stillo_settings_new(NULL);          /* NULL: the ID in STILLO_PLUGIN_ID */
gboolean cpu = stillo_settings_get_boolean(settings, "show-cpu");
double every = stillo_settings_get_number(settings, "interval");
g_autofree char *style = stillo_settings_get_string(settings, "style");
stillo_settings_on_change(settings, reload, NULL);             /* reload(data) on the GLib main loop */
stillo_settings_open(settings);                                /* Settings → Plugins → this plugin */
```

Values come from the user's choices, then the manifest's `Default=`, then `stillo_settings_set_default()`. `stillo_settings_set_string()` stores a value and `stillo_settings_is_set()` tells a chosen value from a default. The Resource Monitor (`src/plugins/monitor.c`) uses all of it.

### Doing things

| Python | JavaScript | Meaning |
|---|---|---|
| `notify(summary, body, icon=, timeout=)` | `notify(summary, body, {icon, timeout})` | Shows a notification from the plugin's name. |
| `do_not_disturb()` / `set_do_not_disturb(on)` | `doNotDisturb()` / `setDoNotDisturb(on)` | Reads or changes the Do Not Disturb switch that the clock's notification center shows. |
| `copy(text)` | `copy(text)` | Puts text on the clipboard with `wl-copy` (Wayland) or `xclip`/`xsel` (Xorg). Returns false when none is installed. |
| `open(uri)` | `open(uri)` | Opens a web address or file with the default app. |
| `run_in_terminal(argv)` | `runInTerminal(argv)` | Opens the user's terminal running a command, such as `["ssh", "host"]`. |

### Without a helper library

Any language works. Own your plugin ID as a name on the session bus, export the interfaces in the [D-Bus contract](#d-bus-contract-plugin-api-v1), and exit on SIGTERM. Keep Awake (Python with PyGObject only) and the C Resource Monitor (`src/plugins/monitor.c`) are complete examples. To read settings without a helper, load the `[Settings]` group of the key file in `STILLO_PLUGIN_SETTINGS` and fall back to the manifest's `Default=` values, as Keep Awake does. A plugin that must also run on a Stillo release older than the helper libraries can ship a copy of `stillo.py` or `stillo.js` next to itself.

## Developing and testing

**Restart quickly.** After editing the program, turn the plugin off and on in Settings. The desktop restarts a running plugin by itself only when `Exec` or `TryExec` in its manifest changes. If the plugin stopped, its page in Settings says why, with the exit status or signal, and has a **Retry** button.

**Run it by hand.** Turn the plugin off in Settings, then start it from a terminal in the Stillo session to see its output and tracebacks:

```sh
cd ~/.local/share/stillo/plugins
STILLO_PLUGIN_ID=org.example.Hello PYTHONPATH=/usr/share/stillo/plugin-sdk ./hello.py
```

For JavaScript use `GJS_PATH` instead of `PYTHONPATH`. While it runs, the search provider and quick settings work as usual, because the desktop asks the running provider by its bus name. Query it directly with `gdbus`:

```sh
gdbus call --session -d org.example.Hello -o /org/stillo/SearchProvider \
  -m org.stillo.SearchProvider1.GetResults "['hello']"
```

**Test without a desktop.** Put the plugin's logic in plain functions and check them with a `--self-test` option, as the examples do. For D-Bus behaviour, start the plugin on a private bus with `dbus-run-session` and call it with `gdbus` or a script. `check-examples.py` in the source tree does this for every example, with stand-ins for notifications, the top bar, a media player, and the clipboard and terminal programs:

```sh
meson test -C build 'example plugins' 'plugin v1 compatibility' --print-errorlogs
```

**Be a good citizen.** Answer searches fast and only when asked. Update the top bar when the text changes rather than every second. Keep data in memory unless the user has agreed to more, and put files in `~/.config` (settings), `~/.local/state` (state) or `~/.cache` (caches), readable only by the user. Send nothing over the network that identifies the user, and say in the description what the plugin sends.

## Sharing a plugin

A plugin is two files, or a folder of files: the manifest and the program, plus any data it reads. Users install it into `~/.local/share/stillo/plugins/`. Distribution packages install it into `/usr/share/stillo/plugins/`. When IDs collide, a valid user manifest takes precedence over system ones. Name the runtime in `TryExec`, list other requirements in the description, and keep the files executable with a shebang line.

## D-Bus contract (plugin API v1)

### Environment

The desktop starts each enabled plugin once, in the manifest's folder, with:

| Variable | Value |
|---|---|
| `STILLO_PLUGIN_ID` | The plugin ID. |
| `STILLO_PLUGIN_API_VERSION` | `1`. |
| `STILLO_PLUGIN_SETTINGS` | The path of the plugin's settings file (additive in v1). |
| `STILLO_PLUGIN_MANIFEST` | The path of the plugin's manifest, where the helpers find each setting's default (additive in v1). |
| `PYTHONPATH`, `GJS_PATH` | The helper library folder, `/usr/share/stillo/plugin-sdk`, ahead of any existing value (additive in v1). |

### Search, quick settings and shortcuts

A plugin lists the capability in `Provides`, owns its plugin ID as a name on the session bus, and exports the matching interface. Hosts without a capability ignore the key, so the same plugin still loads there.

| Capability | Object and interface | Members |
|---|---|---|
| `search` | `/org/stillo/SearchProvider`, `org.stillo.SearchProvider1` | `GetResults(as terms) → a(ssss)` with result ID, title, description and icon name. `Activate(s result, as terms, u timestamp)`. |
| `quick-settings` | `/org/stillo/QuickSettings`, `org.stillo.QuickSettings1` | `GetItems() → a(sssb)` with item ID, label, icon name and state. `SetActive(s item, b active)`. Signal `ItemsChanged()`. Optional: `GetMenu(s item) → (s subtitle, a(sssb) entries)` with entry ID, label, icon name and checked, and `ActivateEntry(s item, s entry)`. |
| `shortcuts` | `/org/stillo/Shortcuts`, `org.stillo.Shortcuts1` | `Activate(s action, u timestamp)` for an action named by a `[Shortcut <action>]` group. |
| `desktop-widgets` | `/org/stillo/DesktopWidgets`, `org.stillo.DesktopWidgets1` | `GetWidgets() → a(sa{sv})` with widget ID and content. `Activate(s widget, s item)`. Signal `WidgetsChanged()`. |

Search terms arrive folded to lower case and split into words. The library shows the first five results per plugin under **From plugins**. A provider that does not answer within half a second is skipped for that query and reported in Settings. Quick settings appear as pills after the built-in ones. A plain item switches with `SetActive` when clicked. An item whose `GetMenu` returns entries shows its subtitle under the label and opens a submenu instead, with a check beside each checked entry; choosing one calls `ActivateEntry`. Emit `ItemsChanged()` after the menu changes too.

### Desktop widgets

A widget ID uses letters, digits, `-` and `_`. Its content dictionary has these optional keys, matching the helper fields above: `title` (s), `icon` (s), `tint` (s), `size` (s: `small`, `medium`, `large`, `wide` or `extra-large`), `sizes` (as), `headline` (s), `headline-icon` (s), `caption` (s), `gauges` (`a(ssd)`: label, value, fraction), `rows` (`a(sss)`: icon, label, value), `row-ids` (as: one ID per row, in order; an empty string leaves that row unclickable; hosts that do not know the key ignore it), `items` (`a(sss)`: ID, title, detail), `sections` (`a(ssa(sss))`: title, badge, items), `chart` (ad), `chart-label` (s) and `footnote` (s). Unknown keys are ignored, so later hosts can add more. Emit `WidgetsChanged()` whenever the content changes; the desktop then calls `GetWidgets()` again. Updating a few times a minute at most keeps the desktop idle. `Activate(widget, item)` reports a click, with an item ID from `items` or `sections`, a row ID from `row-ids`, or an empty string for the widget itself.

The user's choices are in `org.stillo.desktop.widgets`: `show-widgets`, `corner`, `placement` (plugin ID to `top-bar`, `desktop` or `both`), `hidden`, `sizes`, `positions`, `locked`, `spacing` and `show-grid`. A plugin may read `placement` to skip work for a place it is not shown in, but does not need to.

### Top-bar items

Publish a StatusNotifierItem on the session bus and register it with `org.kde.StatusNotifierWatcher`, which the shell implements. Items can provide named or pixmap icons, attention state, title, tooltip, activation, scroll actions and `com.canonical.dbusmenu` menus. The shell also renders `XAyatanaLabel` and refetches the item's properties after any of its signals. [StatusNotifierItem specification](https://specifications.freedesktop.org/status-notifier-item/latest/)

### Managing plugins

The shell exports `org.stillo.Plugins1` on service `org.stillo.Plugins` at object `/org/stillo/Plugins`. `List()` returns tuples of ID, localized name, description, enabled state and running state. `SetEnabled(id, boolean)` changes the preference. `Reload()` schedules a rescan. Subscribe to `Changed()` to refresh a management UI.

Later v1 hosts add these methods. Check for them before use, because older hosts lack them:

- `Diagnostics()` returns `a(sss)` tuples of subject, severity (`error`, `warning` or `info`) and message. The subject is a plugin ID, or the manifest path when no usable ID exists. It explains skipped manifests (for example "Written for plugin API 2"), ignored shortcut or setting groups, missing `TryExec` programs, crashes with their exit status or signal, and provider faults.
- `Retry(id)` starts an enabled plugin that has stopped, without toggling it off and on.
- `Providers(capability)` lists the running plugins that offer `search`, `quick-settings`, `shortcuts`, `desktop-widgets` or another capability word.
- `Describe(id) → a{sv}` returns `icon` (s), `runtime` (s: Python, JavaScript, C, Shell or empty), `provides` (as), `directory` (s), `settings-file` (s), `shortcuts` (`a(sss)`: action, name, suggested binding) and `settings` (`aa{sv}`, one dictionary per `[Setting]` group with `key`, `type`, `name`, `description`, `default`, and when given `choices` `a(ss)`, `min`, `max`, `step` (d), `unit`, `group`, `placeholder`, `list` (b) and `check` (`as`, the full command)).

```sh
gdbus call --session -d org.stillo.Plugins -o /org/stillo/Plugins -m org.stillo.Plugins1.List
gdbus call --session -d org.stillo.Plugins -o /org/stillo/Plugins -m org.stillo.Plugins1.SetEnabled org.example.Hello true
gdbus call --session -d org.stillo.Plugins -o /org/stillo/Plugins -m org.stillo.Plugins1.Describe org.example.Hello
```

## Lifecycle and trust

The shell launches explicitly enabled IDs once and tracks each entry process. Disabling or removing a plugin sends SIGTERM. After a short grace period the supervisor terminates an unresponsive entry process. A change to the launch command restarts the running entry. A failed launch or unexpected exit is reported as enabled and stopped, with Retry. Helpers started by the plugin should be cleaned up by the plugin itself (`on_stop` in the helper libraries).

Install code from authors you trust. Plugins run with the logged-in user's access to files, programs and the session bus. Process separation contains ordinary plugin crashes. Permission-enforced sandboxing, window and workspace hooks, and compositor extensions are future API work.

## Upgrade compatibility

The v1 contract covers the manifest fields and argument parsing above, environment names, and the D-Bus method, signal and tuple signatures. An additive release can introduce optional manifest keys or new interface members. Existing keys, methods, result shapes, IDs and action meanings keep their v1 behaviour. A breaking change requires a new major version and an explicit migration path. When a new major ships, hosts keep loading every earlier major they supported, so an installed v1 plugin keeps working after the upgrade. The helper libraries follow the same rule: new functions may appear, and existing ones keep their behaviour. Third-party GTK, interpreter and system-package dependencies have their own compatibility policies.

Run `meson test -C build 'plugin v1 compatibility' --print-errorlogs` before releasing a host update. The test starts an isolated D-Bus and loads unchanged external v1 fixtures written in Python, C and (when GJS is installed) JavaScript. It checks their arguments and environment and applies unknown additive metadata without a restart. It also rejects an incompatible major and checks each diagnostic, then exercises crash, `Retry`, disable and the optional capabilities through Keep Awake, and `Describe` with settings and icons. The fixtures are frozen: `compat-v1/FROZEN` records their checksums and the test fails if one changes. Add a new fixture for new behaviour instead of editing one. The test needs Python 3 and D-Bus tools, and PyGObject for the capability part.
