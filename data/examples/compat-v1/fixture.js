#!/usr/bin/env gjs
// Frozen plugin used as an external v1 consumer written for GJS. Do not change: see FROZEN.
const GLib = imports.gi.GLib;

const pid = parseInt(GLib.file_read_link('/proc/self'), 10);
const line = JSON.stringify([pid, GLib.getenv('FAGRAN_PLUGIN_ID'),
    GLib.getenv('FAGRAN_PLUGIN_API_VERSION'), ARGV]) + '\n';
const log = GLib.getenv('FAGRAN_COMPAT_LOG');
const [, previous] = GLib.file_test(log, GLib.FileTest.EXISTS) ? GLib.file_get_contents(log) : [true, ''];
GLib.file_set_contents(log, (previous instanceof Uint8Array ? new TextDecoder().decode(previous) : previous) + line);
new GLib.MainLoop(null, false).run();
