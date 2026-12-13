#!/usr/bin/env gjs
// Focus Timer: an example Stillo plugin in JavaScript, built on the stillo.js helper.
//
// A focus timer in the Pomodoro style: work for 25 minutes, take a 5 minute break, and a longer break
// after every fourth session. It shows:
//   - a top-bar item with the time left and a menu to start, pause or stop,
//   - a Focus pill in the quick settings panel,
//   - a shortcut (Super+Shift+F) that starts or stops a focus session,
// and turns on Do Not Disturb while you focus (and back off afterwards, if it was off before).
//
// Run `focus-timer.js --self-test` to check the phase logic without a desktop.
'use strict';

const {GLib} = imports.gi;

const ICON = 'alarm-symbolic';

// Pure timer state, so it can be tested without D-Bus. Times are in seconds.
var Timer = class Timer {
    constructor(lengths) {
        this.lengths = lengths; // {focus, short, long, rounds}
        this.phase = 'idle';    // idle, focus, short, long
        this.left = 0;
        this.paused = false;
        this.done = 0;          // focus sessions finished since the last long break
    }

    start(phase) {
        this.phase = phase;
        this.left = this.lengths[phase] * 60;
        this.paused = false;
    }

    stop() {
        this.phase = 'idle';
        this.left = 0;
        this.paused = false;
    }

    // Advance by `seconds`. Returns the phase that just ended, or null.
    tick(seconds = 1) {
        if (this.phase === 'idle' || this.paused) return null;
        this.left = Math.max(0, this.left - seconds);
        if (this.left > 0) return null;
        const ended = this.phase;
        if (ended === 'focus') {
            this.done++;
            if (this.done >= this.lengths.rounds) {
                this.done = 0;
                this.start('long');
            } else {
                this.start('short');
            }
        } else {
            this.start('focus');
        }
        return ended;
    }

    // Short text for the top bar: minutes while more than one is left, then seconds.
    label() {
        if (this.phase === 'idle') return '';
        const text = this.left > 60 ? `${Math.ceil(this.left / 60)}m`
            : `0:${String(this.left).padStart(2, '0')}`;
        return this.paused ? `${text} ⏸` : text;
    }
};

const NAMES = {idle: 'Not running', focus: 'Focus', short: 'Short break', long: 'Long break'};

function selfTest() {
    const t = new Timer({focus: 25, short: 5, long: 15, rounds: 2});
    const checks = [];
    t.start('focus');
    checks.push(['starts at 25m', t.label() === '25m']);
    checks.push(['no end mid-way', t.tick(60) === null && t.label() === '24m']);
    checks.push(['seconds at the end', (t.tick(24 * 60 - 30), t.label()) === '0:30']);
    checks.push(['focus ends into a short break', t.tick(30) === 'focus' && t.phase === 'short']);
    t.paused = true;
    checks.push(['pause holds', t.tick(600) === null && t.left === 300]);
    t.paused = false;
    t.tick(300);
    t.tick(25 * 60);
    checks.push(['second round gives a long break', t.phase === 'long' && t.done === 0]);
    t.stop();
    checks.push(['stop clears', t.phase === 'idle' && t.label() === '']);
    let failed = 0;
    for (const [name, ok] of checks) if (!ok) { printerr(`FAIL ${name}`); failed++; }
    print(failed ? `${failed} failed` : `all ${checks.length} passed`);
    return failed ? 1 : 0;
}

if (ARGV[0] === '--self-test') imports.system.exit(selfTest());

const Stillo = imports.stillo;
const plugin = new Stillo.Plugin();
const s = plugin.settings;
const timer = new Timer({focus: s.get('focus'), short: s.get('short-break'), long: s.get('long-break'),
    rounds: s.get('rounds')});
let quietBefore = null; // Do Not Disturb as it was before we turned it on, or null when we did not
let ticking = 0;

const {MenuItem, Entry} = Stillo;

function quiet(on) {
    if (on && s.get('do-not-disturb') && quietBefore === null) {
        quietBefore = plugin.doNotDisturb();
        plugin.setDoNotDisturb(true);
    } else if (!on && quietBefore !== null) {
        plugin.setDoNotDisturb(quietBefore);
        quietBefore = null;
    }
}

function refresh() {
    indicator.setLabel(timer.label());
    indicator.setTooltip(timer.phase === 'idle' ? 'Focus timer' : `${NAMES[timer.phase]}: ${timer.label()} left`);
    indicator.refreshMenu();
    pill.update({active: timer.phase === 'focus', label: timer.phase === 'idle' ? 'Focus' : NAMES[timer.phase]});
}

function schedule() {
    if (ticking) GLib.source_remove(ticking);
    ticking = 0;
    if (timer.phase === 'idle' || timer.paused) return;
    ticking = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 1, () => {
        const ended = timer.tick(1);
        if (ended) {
            quiet(timer.phase === 'focus');
            plugin.notify(ended === 'focus' ? 'Time for a break' : 'Back to focus',
                ended === 'focus' ? `${NAMES[timer.phase]}: ${timer.lengths[timer.phase]} minutes.`
                    : `Focus for ${timer.lengths.focus} minutes.`, {icon: ICON});
        }
        // The top bar shows whole minutes, so only tell it when the text changes.
        if (ended || timer.left <= 60 || timer.left % 60 === 0) refresh();
        return GLib.SOURCE_CONTINUE;
    });
}

function start(phase) {
    timer.start(phase);
    quiet(phase === 'focus');
    schedule();
    refresh();
}

function stop() {
    timer.stop();
    timer.done = 0;
    quiet(false);
    schedule();
    refresh();
}

function togglePause() {
    timer.paused = !timer.paused;
    schedule();
    refresh();
}

const indicator = plugin.indicator(ICON, {
    title: 'Focus Timer',
    menu: () => {
        const running = timer.phase !== 'idle';
        const rows = [new MenuItem(running ? `${NAMES[timer.phase]} · ${timer.label()} left` : 'Focus timer',
            {enabled: false})];
        rows.push(MenuItem.divider());
        rows.push(new MenuItem(`Focus for ${timer.lengths.focus} minutes`, {onClick: () => start('focus')}));
        rows.push(new MenuItem(`Short break (${timer.lengths.short} min)`, {onClick: () => start('short')}));
        rows.push(new MenuItem(`Long break (${timer.lengths.long} min)`, {onClick: () => start('long')}));
        if (running) {
            rows.push(MenuItem.divider());
            rows.push(new MenuItem(timer.paused ? 'Resume' : 'Pause', {onClick: togglePause}));
            rows.push(new MenuItem('Stop', {onClick: stop}));
        }
        return rows;
    },
});

const pill = plugin.quickSetting('focus', 'Focus', {
    icon: ICON,
    menu: () => {
        const running = timer.phase !== 'idle';
        const entries = [new Entry('focus', `Focus for ${timer.lengths.focus} minutes`, {icon: ICON,
            checked: timer.phase === 'focus'})];
        entries.push(new Entry('short', `Short break (${timer.lengths.short} min)`, {checked: timer.phase === 'short'}));
        entries.push(new Entry('long', `Long break (${timer.lengths.long} min)`, {checked: timer.phase === 'long'}));
        if (running) {
            entries.push(new Entry('pause', timer.paused ? 'Resume' : 'Pause'));
            entries.push(new Entry('stop', 'Stop'));
        }
        return [running ? `${NAMES[timer.phase]} · ${timer.label()} left` : 'Not running', entries];
    },
    onEntry: id => ({focus: () => start('focus'), short: () => start('short'), long: () => start('long'),
        pause: togglePause, stop})[id](),
});

plugin.shortcut('toggle', () => (timer.phase === 'idle' ? start('focus') : stop()));

plugin.onSettingsChanged(() => {
    Object.assign(timer.lengths, {focus: s.get('focus'), short: s.get('short-break'), long: s.get('long-break'),
        rounds: s.get('rounds')});
    if (!s.get('do-not-disturb')) quiet(false);
    else if (timer.phase === 'focus') quiet(true);
    refresh();
});
plugin.onStop(() => quiet(false));
refresh();
plugin.run();
