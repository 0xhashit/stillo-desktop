// Stillo plugin helper for JavaScript (GJS).
//
// A Stillo plugin is a separate program that talks to the desktop over the session D-Bus. This module
// does the D-Bus part, so a plugin only says what it offers:
//
//     #!/usr/bin/env gjs
//     const Stillo = imports.stillo;
//     const plugin = new Stillo.Plugin();
//     plugin.quickSetting('demo', 'Demo', {icon: 'starred-symbolic', onToggle: active => print(active)});
//     plugin.run();
//
// It covers plugin API v1: search results, quick settings (with optional submenus), shortcuts, a top-bar
// item with a menu (StatusNotifierItem and com.canonical.dbusmenu, no GTK needed), the plugin's own
// settings from Settings > Plugins, notifications, Do Not Disturb, the clipboard and launching things.
// The reference is PLUGINS.md beside the example plugins.
//
// The desktop puts this module on GJS_PATH for every plugin it starts, so `imports.stillo` finds it. A
// plugin that must also run on an older Stillo can ship a copy next to itself and add its own
// directory to imports.searchPath. Needs GJS 1.66 or newer.
'use strict';

const {Gio, GLib} = imports.gi;

var API_VERSION = 1;
var VERSION = '1.0';

const SEARCH_PATH = '/org/stillo/SearchProvider', SEARCH = 'org.stillo.SearchProvider1';
const QUICK_PATH = '/org/stillo/QuickSettings', QUICK = 'org.stillo.QuickSettings1';
const SHORTCUT_PATH = '/org/stillo/Shortcuts', SHORTCUTS = 'org.stillo.Shortcuts1';
const WIDGETS_PATH = '/org/stillo/DesktopWidgets', WIDGETS = 'org.stillo.DesktopWidgets1';
const ITEM_PATH = '/StatusNotifierItem', ITEM = 'org.kde.StatusNotifierItem';
const MENU_PATH = '/MenuBar', MENU = 'com.canonical.dbusmenu';
const WATCHER = 'org.kde.StatusNotifierWatcher';

const XML = {
    [SEARCH]: `<interface name="${SEARCH}">
      <method name="GetResults"><arg type="as" direction="in"/><arg type="a(ssss)" direction="out"/></method>
      <method name="Activate"><arg type="s" direction="in"/><arg type="as" direction="in"/>
        <arg type="u" direction="in"/></method></interface>`,
    [WIDGETS]: `<interface name="${WIDGETS}">
      <method name="GetWidgets"><arg type="a(sa{sv})" direction="out"/></method>
      <method name="Activate"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
      <signal name="WidgetsChanged"/></interface>`,
    [QUICK]: `<interface name="${QUICK}">
      <method name="GetItems"><arg type="a(sssb)" direction="out"/></method>
      <method name="SetActive"><arg type="s" direction="in"/><arg type="b" direction="in"/></method>
      <method name="GetMenu"><arg type="s" direction="in"/><arg type="s" direction="out"/>
        <arg type="a(sssb)" direction="out"/></method>
      <method name="ActivateEntry"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
      <signal name="ItemsChanged"/></interface>`,
    [SHORTCUTS]: `<interface name="${SHORTCUTS}">
      <method name="Activate"><arg type="s" direction="in"/><arg type="u" direction="in"/></method></interface>`,
    [ITEM]: `<interface name="${ITEM}">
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
      <signal name="XAyatanaNewLabel"><arg type="s"/><arg type="s"/></signal></interface>`,
    [MENU]: `<interface name="${MENU}">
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
      <signal name="ItemActivationRequested"><arg type="i"/><arg type="u"/></signal></interface>`,
};

function iface(name) {
    return Gio.DBusNodeInfo.new_for_xml(`<node>${XML[name]}</node>`).interfaces[0];
}

const v = (type, value) => new GLib.Variant(type, value);

// A search result: {id, title, description, icon}. Plain objects with those fields work too.
var Result = class Result {
    constructor(id, title, description = '', icon = '') {
        Object.assign(this, {id: String(id), title: String(title), description: String(description), icon: String(icon)});
    }
};

// One choice in a quick setting's submenu: {id, label, icon, checked}.
var Entry = class Entry {
    constructor(id, label, {icon = '', checked = false} = {}) {
        Object.assign(this, {id: String(id), label: String(label), icon, checked: Boolean(checked)});
    }
};

// One row of a top-bar menu. checked: undefined for a plain row, true/false for a check row; radio
// draws it as a radio. MenuItem.divider() makes a separator. iconData (PNG bytes, a Uint8Array) is a
// picture of the plugin's own and wins over the icon name.
var MenuItem = class MenuItem {
    constructor(label, {onClick = null, checked, radio = false, enabled = true, icon = '', iconData = null} = {}) {
        Object.assign(this, {label, onClick, checked, radio, enabled, icon, iconData, separator: false});
    }

    static divider() {
        const item = new MenuItem('');
        item.separator = true;
        return item;
    }
};

// A pill in the quick settings panel. Change it with update(); the panel follows.
var QuickSetting = class QuickSetting {
    constructor(plugin, id, label, {icon = '', active = false, onToggle = null, menu = null, onEntry = null}) {
        Object.assign(this, {_plugin: plugin, id, label, icon, active: Boolean(active), onToggle, menu, onEntry});
    }

    update({label, icon, active} = {}) {
        if (label !== undefined) this.label = label;
        if (icon !== undefined) this.icon = icon;
        if (active !== undefined) this.active = Boolean(active);
        this._plugin._emit(QUICK_PATH, QUICK, 'ItemsChanged');
    }
};

// Content of a desktop widget: a ring (fraction 0..1, or -1 for the value alone), a labelled line, and a
// clickable entry whose id comes back to onActivate.
var Gauge = class Gauge {
    constructor(label, value, fraction = -1) {
        Object.assign(this, {label: String(label), value: String(value), fraction: Number(fraction)});
    }
};

// A row with an id is clickable, like an Item: the id comes back to onActivate.
var Row = class Row {
    constructor(label, value, {icon = '', id = ''} = {}) {
        Object.assign(this, {label: String(label), value: String(value), icon, id: String(id)});
    }
};

var Item = class Item {
    constructor(id, title, detail = '') {
        Object.assign(this, {id: String(id), title: String(title), detail: String(detail)});
    }
};

// A titled group of items, such as "Review requests"; badge is short text such as a count. Wide widgets
// show sections side by side.
var Section = class Section {
    constructor(title, items = [], {badge = ''} = {}) {
        Object.assign(this, {title: String(title), items, badge: String(badge)});
    }
};

// A widget on the desktop, drawn by the desktop. size is small (1x1 cells), medium (2x1), large (2x2), wide
// (4x1) or extra-large (4x2). update({headline, headlineIcon, caption, gauges, rows, items, sections, chart,
// chartLabel, footnote, title, icon, tint}) changes what it shows; every field is optional.
var Widget = class Widget {
    constructor(plugin, id, title, {icon = '', size = 'small', sizes = null, tint = '', onActivate = null} = {}) {
        Object.assign(this, {_plugin: plugin, id: String(id), size, sizes: sizes || [size], onActivate});
        this.content = {title, icon, tint};
    }

    update(fields = {}) {
        Object.assign(this.content, fields);
        this._plugin._emit(WIDGETS_PATH, WIDGETS, 'WidgetsChanged');
    }

    _variant() {
        const c = this.content, out = {size: v('s', this.size), sizes: v('as', this.sizes)};
        const text = {title: 'title', icon: 'icon', tint: 'tint', headline: 'headline', headlineIcon: 'headline-icon',
            caption: 'caption', chartLabel: 'chart-label', footnote: 'footnote'};
        for (const [field, key] of Object.entries(text))
            if (c[field]) out[key] = v('s', String(c[field]));
        if (c.gauges && c.gauges.length) out.gauges = v('a(ssd)', c.gauges.map(g => [g.label, g.value, g.fraction]));
        if (c.rows && c.rows.length) {
            out.rows = v('a(sss)', c.rows.map(r => [r.icon || '', r.label, r.value]));
            if (c.rows.some(r => r.id)) out['row-ids'] = v('as', c.rows.map(r => r.id || ''));
        }
        if (c.items && c.items.length) out.items = v('a(sss)', c.items.map(i => [i.id, i.title, i.detail || '']));
        if (c.sections && c.sections.length)
            out.sections = v('a(ssa(sss))', c.sections.map(s => [s.title, s.badge || '',
                s.items.map(i => [i.id, i.title, i.detail || ''])]));
        if (c.chart && c.chart.length) out.chart = v('ad', c.chart.map(x => Math.max(0, Math.min(1, Number(x)))));
        return out;
    }
};

// An icon, optional text and optional menu in the top bar. menu is an array of MenuItem or a function
// returning one, called each time the menu opens. With a menu and no onActivate, a click opens the menu.
var Indicator = class Indicator {
    constructor(plugin, icon, {label = '', title, menu = null, onActivate = null, onScroll = null}) {
        Object.assign(this, {_plugin: plugin, icon, label, title, menu, onActivate, onScroll});
        this.tooltip = '';
        this.visible = true;
        this._items = new Map();
        this._revision = 1;
    }

    setLabel(label) {
        this.label = label || '';
        this._plugin._emit(ITEM_PATH, ITEM, 'XAyatanaNewLabel', v('(ss)', [this.label, '']));
    }

    setIcon(icon) {
        this.icon = icon;
        this._plugin._emit(ITEM_PATH, ITEM, 'NewIcon');
    }

    setTitle(title) {
        this.title = title;
        this._plugin._emit(ITEM_PATH, ITEM, 'NewTitle');
    }

    setTooltip(text) {
        this.tooltip = text;
        this._plugin._emit(ITEM_PATH, ITEM, 'NewToolTip');
    }

    setVisible(visible) {
        this.visible = Boolean(visible);
        this._plugin._emit(ITEM_PATH, ITEM, 'NewStatus', v('(s)', [this._status()]));
    }

    setMenu(menu) {
        this.menu = menu;
        this.refreshMenu();
    }

    // Tell the panel to fetch the menu again, for example after a check mark changed.
    refreshMenu() {
        this._revision++;
        this._plugin._emit(MENU_PATH, MENU, 'LayoutUpdated', v('(ui)', [this._revision, 0]));
    }

    _status() {
        return this.visible ? 'Active' : 'Passive';
    }

    _rows() {
        const rows = typeof this.menu === 'function' ? this.menu() : this.menu || [];
        this._items = new Map(rows.map((row, n) => [n + 1, row]));
        return this._items;
    }

    _properties(row) {
        if (row.separator) return {type: v('s', 'separator')};
        const props = {label: v('s', row.label), enabled: v('b', row.enabled !== false)};
        if (row.iconData) props['icon-data'] = new GLib.Variant('ay', row.iconData);
        else if (row.icon) props['icon-name'] = v('s', row.icon);
        if (row.checked !== undefined && row.checked !== null) {
            props['toggle-type'] = v('s', row.radio ? 'radio' : 'checkmark');
            props['toggle-state'] = v('i', row.checked ? 1 : 0);
        }
        return props;
    }

    _layout() {
        const children = [...this._rows()].map(([n, row]) => v('(ia{sv}av)', [n, this._properties(row), []]));
        return [0, {'children-display': v('s', 'submenu')}, children];
    }
};

function keyString(file, group, key) {
    try {
        return file.get_locale_string(group, key, null);
    } catch (e) {
        return null;
    }
}

function convert(kind, raw, fallback) {
    if (kind === 'boolean') return ['true', '1', 'yes'].includes(String(raw).trim().toLowerCase());
    if (kind === 'number') {
        for (const text of [raw, fallback, '0']) {
            const number = Number(text);
            if (text !== null && text !== '' && !Number.isNaN(number)) return number;
        }
    }
    return raw;
}

// The plugin's settings: defaults from [Setting <key>] groups in the manifest, overridden by what the user
// chose in Settings > Plugins. Read with get(key); values have the manifest's type.
var Settings = class Settings {
    constructor(pluginId) {
        this._schema = new Map();
        this._values = new Map();
        this._callbacks = [];
        const manifest = GLib.getenv('STILLO_PLUGIN_MANIFEST') || GLib.build_filenamev([GLib.get_current_dir(), `${pluginId}.plugin`]);
        const file = new GLib.KeyFile();
        try {
            file.load_from_file(manifest, GLib.KeyFileFlags.NONE);
            for (const group of file.get_groups()[0]) {
                if (!group.startsWith('Setting ')) continue;
                this._schema.set(group.slice(8), [keyString(file, group, 'Type') || 'text',
                    keyString(file, group, 'Default') || '']);
            }
        } catch (e) {
            // No manifest beside the program, for example while developing: settings start empty.
        }
        this.path = GLib.getenv('STILLO_PLUGIN_SETTINGS') ||
            GLib.build_filenamev([GLib.get_user_config_dir(), 'stillo', 'plugins', `${pluginId}.ini`]);
        this._load();
        this._monitor = Gio.File.new_for_path(this.path).monitor_file(Gio.FileMonitorFlags.NONE, null);
        this._monitor.connect('changed', (m, f, o, event) => {
            if (![Gio.FileMonitorEvent.CHANGES_DONE_HINT, Gio.FileMonitorEvent.CREATED, Gio.FileMonitorEvent.DELETED,
                Gio.FileMonitorEvent.RENAMED, Gio.FileMonitorEvent.MOVED_IN].includes(event)) return;
            const changed = this._load();
            if (changed.length) this._callbacks.forEach(callback => callback(changed));
        });
    }

    _load() {
        const stored = new Map();
        const file = new GLib.KeyFile();
        try {
            file.load_from_file(this.path, GLib.KeyFileFlags.NONE);
            for (const key of file.get_keys('Settings')[0]) stored.set(key, file.get_string('Settings', key));
        } catch (e) {
            // Nothing chosen yet: defaults apply.
        }
        const values = new Map();
        for (const [key, [kind, fallback]] of this._schema)
            values.set(key, convert(kind, stored.has(key) ? stored.get(key) : fallback, fallback));
        for (const [key, raw] of stored) if (!values.has(key)) values.set(key, raw);
        const keys = new Set([...values.keys(), ...this._values.keys()]);
        const changed = [...keys].filter(key => values.get(key) !== this._values.get(key));
        this._values = values;
        return changed;
    }

    get(key, fallback = undefined) {
        return this._values.has(key) ? this._values.get(key) : fallback;
    }

    has(key) {
        return this._values.has(key);
    }

    keys() {
        return [...this._values.keys()];
    }

    // callback(changedKeys) after the user changes a setting. Plugin.onSettingsChanged does the same.
    onChanged(callback) {
        this._callbacks.push(callback);
    }

    // Store a value, as Settings would. Rarely needed: users change settings in Settings > Plugins.
    set(key, value) {
        const file = new GLib.KeyFile();
        try {
            file.load_from_file(this.path, GLib.KeyFileFlags.KEEP_COMMENTS);
        } catch (e) {
            // A new file.
        }
        file.set_string('Settings', key, String(value));
        GLib.mkdir_with_parents(GLib.path_get_dirname(this.path), 0o700);
        file.save_to_file(this.path);
        this._load();
    }
};

// Put text on the clipboard with wl-copy, xclip or xsel. Returns false if none is installed.
function copyText(text) {
    const tools = [['xclip', '-selection', 'clipboard'], ['xsel', '--clipboard', '--input'], ['wl-copy']];
    if (GLib.getenv('WAYLAND_DISPLAY')) tools.unshift(tools.pop());
    for (const tool of tools) {
        if (!GLib.find_program_in_path(tool[0])) continue;
        const process = Gio.Subprocess.new(tool, Gio.SubprocessFlags.STDIN_PIPE | Gio.SubprocessFlags.STDOUT_SILENCE |
            Gio.SubprocessFlags.STDERR_SILENCE);
        process.communicate_utf8_async(text, null, () => {});
        return true;
    }
    return false;
}

// The running plugin. Declare what it offers, then call run(). plugin.id, plugin.name and plugin.settings
// are ready after construction. Callbacks run on the GLib main loop.
var Plugin = class Plugin {
    constructor(pluginId = null) {
        this.id = pluginId || GLib.getenv('STILLO_PLUGIN_ID') || 'org.stillo.unnamed';
        this.name = this._manifestName() || this.id;
        this.settings = new Settings(this.id);
        this.bus = Gio.bus_get_sync(Gio.BusType.SESSION, null);
        this.loop = new GLib.MainLoop(null, false);
        this._search = null;
        this._quick = [];
        this._shortcuts = new Map();
        this._indicator = null;
        this._indicatorIds = null;
        this._widgets = [];
        this._stop = [];
        this._registered = false;
    }

    _manifestName() {
        const file = new GLib.KeyFile();
        try {
            file.load_from_file(GLib.getenv('STILLO_PLUGIN_MANIFEST') || GLib.build_filenamev([GLib.get_current_dir(), `${this.id}.plugin`]),
                GLib.KeyFileFlags.NONE);
            return file.get_locale_string('Stillo Plugin', 'Name', null);
        } catch (e) {
            return null;
        }
    }

    // results(terms) -> array of Result, called as the user types; terms are lower case words.
    // activate(resultId, terms) runs when a result is chosen. Answer within 0.45 s.
    search(results, activate) {
        this._search = {results, activate};
    }

    // A pill. Without menu, a click calls onToggle(newState). With menu (a function returning
    // [subtitle, [Entry]]), a click opens a submenu and onEntry(entryId) runs.
    quickSetting(id, label, options = {}) {
        const item = new QuickSetting(this, id, label, options);
        this._quick.push(item);
        this._emit(QUICK_PATH, QUICK, 'ItemsChanged');
        return item;
    }

    // A desktop widget (Provides=desktop-widgets). onActivate(itemId) runs on a click; itemId is '' for the
    // widget itself. Fill it with widget.update({...}).
    widget(id, title, options = {}) {
        const item = new Widget(this, id, title, options);
        this._widgets.push(item);
        this._emit(WIDGETS_PATH, WIDGETS, 'WidgetsChanged');
        return item;
    }

    // Run callback() for the manifest's [Shortcut <action>] group.
    shortcut(action, callback) {
        this._shortcuts.set(action, callback);
    }

    // Show an item in the top bar: options {label, title, menu, onActivate, onScroll(delta, orientation)}.
    indicator(icon, options = {}) {
        this._indicator = new Indicator(this, icon, {title: this.name, ...options});
        if (this._registered) this._registerIndicator();
        return this._indicator;
    }

    // callback(changedKeys) after the user changes this plugin's settings.
    onSettingsChanged(callback) {
        this.settings._callbacks.push(callback);
    }

    // callback() just before the plugin exits, for cleanup.
    onStop(callback) {
        this._stop.push(callback);
    }

    notify(summary, body = '', {icon = '', timeout = 4000} = {}) {
        this.bus.call('org.freedesktop.Notifications', '/org/freedesktop/Notifications',
            'org.freedesktop.Notifications', 'Notify',
            v('(susssasa{sv}i)', [this.name, 0, icon, summary, body, [], {}, timeout]),
            null, Gio.DBusCallFlags.NONE, 1000, null, null);
    }

    // True while notifications are paused (Do Not Disturb).
    doNotDisturb() {
        try {
            const reply = this.bus.call_sync('org.freedesktop.Notifications', '/org/freedesktop/Notifications',
                'org.freedesktop.DBus.Properties', 'Get', v('(ss)', ['org.dunstproject.cmd0', 'paused']),
                null, Gio.DBusCallFlags.NONE, 1000, null);
            return reply.deepUnpack()[0].deepUnpack() === true;
        } catch (e) {
            return false;
        }
    }

    // Pause or resume notifications, the same switch as in the clock's notification center.
    setDoNotDisturb(paused) {
        this.bus.call('org.freedesktop.Notifications', '/org/freedesktop/Notifications',
            'org.freedesktop.DBus.Properties', 'Set',
            v('(ssv)', ['org.dunstproject.cmd0', 'paused', v('b', Boolean(paused))]),
            null, Gio.DBusCallFlags.NONE, 1000, null, null);
    }

    copy(text) {
        return copyText(text);
    }

    open(uri) {
        Gio.AppInfo.launch_default_for_uri(uri, null);
    }

    runInTerminal(argv) {
        for (const terminal of [['xdg-terminal-exec'], ['stillo-terminal', '--'], ['x-terminal-emulator', '-e']]) {
            if (!GLib.find_program_in_path(terminal[0])) continue;
            Gio.Subprocess.new([...terminal, ...argv], Gio.SubprocessFlags.NONE);
            return true;
        }
        return false;
    }

    // Open Settings > Plugins with this plugin's settings expanded.
    openSettings() {
        Gio.Subprocess.new(['stillo-settings', '--page', 'plugins', '--plugin', this.id], Gio.SubprocessFlags.NONE);
    }

    // Publish everything and serve until the desktop stops the plugin.
    run() {
        this._register();
        Gio.bus_own_name_on_connection(this.bus, this.id, Gio.BusNameOwnerFlags.NONE, null, () => this.quit());
        let signalAdd;
        try { // GJS 1.80 moved this to GLibUnix; older releases only have the GLib name
            signalAdd = imports.gi.GLibUnix.signal_add ?? GLib.unix_signal_add;
        } catch (e) {
            signalAdd = GLib.unix_signal_add;
        }
        for (const number of [15, 2]) // SIGTERM, SIGINT
            signalAdd(GLib.PRIORITY_DEFAULT, number, () => this.quit());
        this.loop.run();
        for (const callback of this._stop) {
            try {
                callback();
            } catch (e) {
                printerr(`stillo: stop callback failed: ${e}`);
            }
        }
    }

    quit() {
        this.loop.quit();
        return GLib.SOURCE_REMOVE;
    }

    _emit(path, interfaceName, name, params = null) {
        if (this._registered) this.bus.emit_signal(null, path, interfaceName, name, params);
    }

    _register() {
        const call = (...args) => this._call(...args);
        if (this._search) this.bus.register_object(SEARCH_PATH, iface(SEARCH), call, null, null);
        if (this._quick.length) this.bus.register_object(QUICK_PATH, iface(QUICK), call, null, null);
        if (this._shortcuts.size) this.bus.register_object(SHORTCUT_PATH, iface(SHORTCUTS), call, null, null);
        if (this._widgets.length) this.bus.register_object(WIDGETS_PATH, iface(WIDGETS), call, null, null);
        this._registered = true;
        if (this._indicator) this._registerIndicator();
    }

    _registerIndicator() {
        if (this._indicatorIds) return;
        const call = (...args) => this._call(...args);
        const property = (...args) => this._property(...args);
        this._indicatorIds = [
            this.bus.register_object(ITEM_PATH, iface(ITEM), call, property, null),
            this.bus.register_object(MENU_PATH, iface(MENU), call, property, null)];
        // Register now and whenever the panel (the watcher) comes back, for example after a shell restart.
        Gio.bus_watch_name_on_connection(this.bus, WATCHER, Gio.BusNameWatcherFlags.NONE, () => {
            this.bus.call(WATCHER, '/StatusNotifierWatcher', WATCHER, 'RegisterStatusNotifierItem',
                v('(s)', [ITEM_PATH]), null, Gio.DBusCallFlags.NONE, 2000, null, null);
        }, null);
    }

    _property(connection, sender, path, interfaceName, name) {
        const ind = this._indicator;
        if (interfaceName === MENU) {
            return {Version: v('u', 3), TextDirection: v('s', 'ltr'), Status: v('s', 'normal'),
                IconThemePath: v('as', [])}[name] || null;
        }
        const hasMenu = Boolean(ind.menu);
        const values = {
            Category: () => v('s', 'ApplicationStatus'), Id: () => v('s', this.id), Title: () => v('s', ind.title),
            Status: () => v('s', ind._status()), IconName: () => v('s', ind.icon),
            Menu: () => v('o', hasMenu ? MENU_PATH : '/'), ItemIsMenu: () => v('b', hasMenu && !ind.onActivate),
            XAyatanaLabel: () => v('s', ind.label), XAyatanaLabelGuide: () => v('s', ''),
            ToolTip: () => v('(sa(iiay)ss)', [ind.icon, [], ind.title, ind.tooltip]),
        };
        return values[name] ? values[name]() : null;
    }

    _call(connection, sender, path, interfaceName, method, params, invocation) {
        let reply;
        try {
            reply = this._dispatch(interfaceName, method, params.deepUnpack());
        } catch (e) {
            printerr(`stillo: ${interfaceName}.${method} failed: ${e}`);
            invocation.return_dbus_error('org.freedesktop.DBus.Error.Failed', String(e));
            return;
        }
        invocation.return_value(reply || null);
    }

    _dispatch(interfaceName, method, args) {
        if (interfaceName === SEARCH && method === 'GetResults') {
            const rows = (this._search.results(args[0]) || []).map(r =>
                [String(r.id), String(r.title), String(r.description || ''), String(r.icon || '')]);
            return v('(a(ssss))', [rows]);
        }
        if (interfaceName === SEARCH && method === 'Activate') {
            this._search.activate(args[0], args[1]);
            return null;
        }
        if (interfaceName === QUICK) return this._dispatchQuick(method, args);
        if (interfaceName === WIDGETS && method === 'GetWidgets')
            return v('(a(sa{sv}))', [this._widgets.map(w => [w.id, w._variant()])]);
        if (interfaceName === WIDGETS && method === 'Activate') {
            const widget = this._widgets.find(w => w.id === args[0]);
            if (widget && widget.onActivate) widget.onActivate(args[1]);
            return null;
        }
        if (interfaceName === SHORTCUTS && method === 'Activate') {
            const callback = this._shortcuts.get(args[0]);
            if (callback) callback();
            return null;
        }
        if (interfaceName === ITEM) {
            const ind = this._indicator;
            if (method === 'Activate' && ind.onActivate) ind.onActivate();
            else if (method === 'Scroll' && ind.onScroll) ind.onScroll(args[0], args[1]);
            return null;
        }
        if (interfaceName === MENU) return this._dispatchMenu(method, args);
        throw new Error(`unknown method ${method}`);
    }

    _dispatchQuick(method, args) {
        if (method === 'GetItems')
            return v('(a(sssb))', [this._quick.map(i => [i.id, i.label, i.icon || '', i.active])]);
        const item = this._quick.find(i => i.id === args[0]);
        if (method === 'SetActive') {
            if (item && item.onToggle) item.onToggle(Boolean(args[1]));
            return null;
        }
        if (method === 'GetMenu') {
            const [subtitle, entries] = item && item.menu ? item.menu() : ['', []];
            return v('(sa(sssb))', [subtitle || '', entries.map(e => [e.id, e.label, e.icon || '', Boolean(e.checked)])]);
        }
        if (method === 'ActivateEntry') {
            if (item && item.onEntry) item.onEntry(args[1]);
            return null;
        }
        throw new Error(`unknown method ${method}`);
    }

    _dispatchMenu(method, args) {
        const ind = this._indicator;
        if (method === 'GetLayout') return v('(u(ia{sv}av))', [ind._revision, ind._layout()]);
        if (method === 'GetGroupProperties') {
            const wanted = args[0].length ? args[0] : [0, ...ind._items.keys()];
            const root = {'children-display': v('s', 'submenu')};
            return v('(a(ia{sv}))', [wanted.filter(n => n === 0 || ind._items.has(n))
                .map(n => [n, n === 0 ? root : ind._properties(ind._items.get(n))])]);
        }
        if (method === 'GetProperty') {
            const row = ind._items.get(args[0]);
            const props = args[0] === 0 ? {'children-display': v('s', 'submenu')} : row ? ind._properties(row) : {};
            const value = props[args[1]];
            return v('(v)', [value || v('s', '')]);
        }
        if (method === 'Event') {
            this._menuEvent(args[0], args[1]);
            return null;
        }
        if (method === 'EventGroup') {
            for (const [number, event] of args[0]) this._menuEvent(number, event);
            return v('(ai)', [[]]);
        }
        if (method === 'AboutToShow') return v('(b)', [typeof ind.menu === 'function']);
        if (method === 'AboutToShowGroup') return v('(aiai)', [typeof ind.menu === 'function' ? [0] : [], []]);
        throw new Error(`unknown method ${method}`);
    }

    _menuEvent(number, event) {
        const row = this._indicator._items.get(number);
        // Answer the panel first; the callback may change the menu it is about to close.
        if (event === 'clicked' && row && row.onClick) {
            GLib.idle_add(GLib.PRIORITY_DEFAULT, () => {
                row.onClick();
                return GLib.SOURCE_REMOVE;
            });
        }
    }
};
