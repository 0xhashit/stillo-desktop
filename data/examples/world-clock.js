#!/usr/bin/env gjs
'use strict';

// World Clock: another time zone in the top bar. It draws its own AppIndicator rather than using the
// helper's indicator, and uses only the helper's Settings class (imports.stillo), so it shows how to read
// plugin settings from a program built any way you like. The menu switches between a few zones and opens
// the plugin's settings, where any time zone can be typed.

imports.gi.versions.Gtk = '3.0';
imports.gi.versions.AyatanaAppIndicator3 = '0.1';
const {Gtk, GLib, AyatanaAppIndicator3: Indicator} = imports.gi;
const Stillo = imports.stillo;

const ID = GLib.getenv('STILLO_PLUGIN_ID') || 'org.stillo.example-clock';
const settings = new Stillo.Settings(ID);

Gtk.init(null);
const clock = Indicator.Indicator.new('stillo-world-clock', 'preferences-system-time-symbolic',
    Indicator.IndicatorCategory.APPLICATION_STATUS);
clock.set_title('World Clock');

const zones = [
    ['UTC', 'UTC'],
    ['Vienna', 'Europe/Vienna'],
    ['New York', 'America/New_York'],
    ['Tokyo', 'Asia/Tokyo'],
];
let timer = 0;

// The zone from the settings. GLib.TimeZone.new_identifier returns null for a name it does not know.
function zone() {
    const name = String(settings.get('zone', 'UTC')).trim() || 'UTC';
    return GLib.TimeZone.new_identifier(name) || GLib.TimeZone.new_utc();
}

function update() {
    const now = GLib.DateTime.new_now(zone());
    const time = now.format(settings.get('format', '24') === '12' ? '%l:%M %p' : '%H:%M').trim();
    const name = String(settings.get('name', '')).trim() || now.format('%Z');
    clock.set_label(`${name} ${time}`, 'Vienna 00:00 AM');
    if (timer) GLib.source_remove(timer);
    timer = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, Math.max(1, 60 - now.get_second()), () => {
        timer = 0;
        update();
        return GLib.SOURCE_REMOVE;
    });
}

const menu = new Gtk.Menu();
const radios = [];
let syncing = false;
for (const [label, identifier] of zones) {
    // Check items drawn as radios, so none is ticked when a zone typed in Settings is not in this list.
    const item = Gtk.CheckMenuItem.new_with_label(label);
    item.set_draw_as_radio(true);
    item.connect('toggled', () => {
        if (syncing) return;
        if (!item.get_active()) { // a ticked zone stays ticked when chosen again
            syncMenu();
            return;
        }
        settings.set('zone', identifier);
        settings.set('name', ''); // the zone's own abbreviation
        syncMenu();
        update();
    });
    radios.push([identifier, item]);
    menu.append(item);
}
menu.append(new Gtk.SeparatorMenuItem());
const more = Gtk.MenuItem.new_with_label('World Clock Settings…');
more.connect('activate', () => GLib.spawn_async(null, ['stillo-settings', '--page', 'plugins', '--plugin', ID], null,
    GLib.SpawnFlags.SEARCH_PATH, null));
menu.append(more);

function syncMenu() {
    syncing = true;
    const current = String(settings.get('zone', 'UTC')).trim();
    for (const [identifier, item] of radios) item.set_active(identifier === current);
    syncing = false;
}

settings.onChanged(() => {
    syncMenu();
    update();
});
menu.show_all();
clock.set_menu(menu);
clock.set_status(Indicator.IndicatorStatus.ACTIVE);
syncMenu();
update();
GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, 15, () => {
    clock.set_status(Indicator.IndicatorStatus.PASSIVE);
    Gtk.main_quit();
    return GLib.SOURCE_REMOVE;
});
Gtk.main();
