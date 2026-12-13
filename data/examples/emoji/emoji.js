#!/usr/bin/env gjs
// Emoji & Symbols: an example Stillo plugin in JavaScript, built on the stillo.js helper.
//
// In the overview search, type a colon and a word (":smile", ":arrow right", ":euro") or start with
// "emoji" or "symbol". Enter copies the character, ready to paste. Shows how a plugin ships its own data
// file and answers searches quickly from memory.
//
// Run `emoji.js --self-test` to check the matching without a desktop.
'use strict';

const {GLib} = imports.gi;

// [character, kind ('e' emoji or 's' symbol), name, keywords]
function load(path) {
    const [, bytes] = GLib.file_get_contents(path);
    const rows = [];
    for (const line of new TextDecoder().decode(bytes).split('\n')) {
        if (!line || line.startsWith('#')) continue;
        const [character, kind, name, keywords = ''] = line.split('\t');
        rows.push({character, kind, name, words: `${name} ${keywords}`.split(/[\s-]+/).filter(Boolean)});
    }
    return rows;
}

// Lower score is better: exact words before prefixes, early words before late ones, short names before
// long ones, emoji before symbols. null when a query word matches nothing.
function score(row, words) {
    let total = 0;
    for (const word of words) {
        let best = null;
        row.words.forEach((candidate, index) => {
            let value = null;
            if (candidate === word) value = index * 0.5;
            else if (candidate.startsWith(word)) value = 3 + index * 0.5;
            if (value !== null && (best === null || value < best)) best = value;
        });
        if (best === null) return null;
        total += best;
    }
    const extra = Math.max(0, row.name.split(/[\s-]+/).length - words.length);
    return total + extra * 1.5 + (row.kind === 'e' ? 0 : 1);
}

function find(rows, words, {limit = 5, symbols = true} = {}) {
    const hits = [];
    for (const row of rows) {
        if (!symbols && row.kind === 's') continue;
        const value = score(row, words);
        if (value !== null) hits.push([value, row]);
    }
    hits.sort((a, b) => a[0] - b[0]);
    return hits.slice(0, limit).map(([, row]) => row);
}

// The words to look up, or null when the query is not meant for this plugin.
function query(terms, plain) {
    if (!terms.length) return null;
    if (terms[0].startsWith(':') && terms[0].length > 1) return [terms[0].slice(1), ...terms.slice(1)];
    if (['emoji', 'symbol', 'symbols'].includes(terms[0]) && terms.length > 1) return terms.slice(1);
    if (plain && terms.join('').length >= 3) return terms;
    return null;
}

const here = GLib.path_get_dirname(imports.system.programPath || GLib.get_current_dir());
const rows = load(GLib.build_filenamev([here, 'emoji-data.txt']));

function selfTest() {
    const checks = [
        ['smile finds a smiling face', find(rows, ['smile'])[0].name.includes('smil')],
        ['euro sign', find(rows, ['euro'])[0].character === '€'],
        ['arrow right', find(rows, ['arrow', 'right'])[0].character === '→'],
        ['thumbs up alias', find(rows, ['thumbs', 'up'])[0].character === '👍'],
        ['no match', find(rows, ['zzzzq']).length === 0],
        ['colon query', JSON.stringify(query([':heart', 'red'], false)) === '["heart","red"]'],
        ['plain off', query(['firefox'], false) === null],
        ['keyword', JSON.stringify(query(['emoji', 'cat'], false)) === '["cat"]'],
        ['no symbols', find(rows, ['euro'], {symbols: false}).every(r => r.kind === 'e')],
        ['result limit', find(rows, ['face'], {limit: 9}).length === 9 && find(rows, ['face'], {limit: 2}).length === 2],
    ];
    let failed = 0;
    for (const [name, ok] of checks) if (!ok) { printerr(`FAIL ${name}`); failed++; }
    print(failed ? `${failed} failed` : `all ${checks.length} passed (${rows.length} characters)`);
    return failed ? 1 : 0;
}

if (ARGV[0] === '--self-test') imports.system.exit(selfTest());

const Stillo = imports.stillo;
const plugin = new Stillo.Plugin();

plugin.search(terms => {
    const words = query(terms, plugin.settings.get('plain'));
    if (!words) return [];
    return find(rows, words, {symbols: plugin.settings.get('symbols'), limit: plugin.settings.get('results', 5)}).map(row => {
        const code = [...row.character].map(c => `U+${c.codePointAt(0).toString(16).toUpperCase()}`).join(' ');
        const name = row.name.charAt(0).toUpperCase() + row.name.slice(1);
        return new Stillo.Result(row.character, `${row.character}   ${name}`, `${code} · Enter copies it`,
            row.kind === 'e' ? 'face-smile-symbolic' : 'insert-text-symbolic');
    });
}, character => {
    if (!plugin.copy(character))
        plugin.notify('Could not copy', 'Install wl-clipboard (Wayland) or xclip (Xorg).');
});
plugin.run();
