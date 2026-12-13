#!/usr/bin/env gjs
// Calculator: an example Stillo plugin in JavaScript, built on the stillo.js helper.
//
// Type a sum, a unit conversion or a currency conversion in the overview search:
//     2^10 / 3        sqrt(2) * pi       15% of 80
//     12 km in mi     72 f to c          1.5 gib in mb
//     12 eur in usd   (rates from the European Central Bank, if turned on in its settings)
// Press Enter on the result to copy it.
//
// Run `calculator.js --self-test` to check the parser without a desktop.
'use strict';

const {GLib} = imports.gi;

// ---- Arithmetic: a small recursive-descent parser (no eval) ----------------------------------------

const FUNCTIONS = {
    sqrt: Math.sqrt, cbrt: Math.cbrt, abs: Math.abs, round: Math.round, floor: Math.floor, ceil: Math.ceil,
    exp: Math.exp, ln: Math.log, log: Math.log10, log2: Math.log2,
    sin: x => Math.sin(x), cos: x => Math.cos(x), tan: x => Math.tan(x),
    asin: Math.asin, acos: Math.acos, atan: Math.atan,
};
const CONSTANTS = {pi: Math.PI, e: Math.E, tau: 2 * Math.PI};

function tokenize(text) {
    const tokens = [];
    const pattern = /\s*(?:(\d+(?:[.,]\d+)?(?:e[+-]?\d+)?|[.,]\d+)|([a-z_][a-z0-9_]*)|(\*\*|[-+*/^%()×÷!]))/y;
    let match;
    pattern.lastIndex = 0;
    while (pattern.lastIndex < text.length) {
        const start = pattern.lastIndex;
        match = pattern.exec(text);
        if (!match) {
            if (/^\s*$/.test(text.slice(start))) break;
            throw new Error('unexpected input');
        }
        if (match[1] !== undefined) tokens.push({type: 'number', value: Number(match[1].replace(',', '.'))});
        else if (match[2] !== undefined) tokens.push({type: 'name', value: match[2]});
        else tokens.push({type: 'op', value: {'**': '^', '×': '*', '÷': '/'}[match[3]] || match[3]});
    }
    return tokens;
}

function parse(text) {
    const tokens = tokenize(text);
    let at = 0;
    const peek = () => tokens[at];
    const take = () => tokens[at++];
    const isOp = (value) => peek() && peek().type === 'op' && peek().value === value;

    function expression() {
        let value = term();
        while (isOp('+') || isOp('-')) value = take().value === '+' ? value + term() : value - term();
        return value;
    }
    function term() {
        let value = unary();
        for (;;) {
            if (isOp('*')) { take(); value *= unary(); }
            else if (isOp('/')) { take(); value /= unary(); }
            else if (peek() && peek().type === 'name' && peek().value === 'mod') { take(); value %= unary(); }
            // "15% of 80" and "15 % 80" read as a percentage of the right side.
            else if (isOp('%') && tokens[at + 1] && tokens[at + 1].value === 'of') { take(); take(); value = value / 100 * unary(); }
            else if (isOp('%')) { take(); value /= 100; }
            // Implicit multiplication: 2pi, 3(4+1), 2 sqrt(9).
            else if (peek() && (peek().type === 'name' || isOp('('))) value *= unary();
            else return value;
        }
    }
    function unary() {
        if (isOp('-')) { take(); return -unary(); }
        if (isOp('+')) { take(); return unary(); }
        return power();
    }
    function power() {
        let base = postfix();
        if (isOp('^')) { take(); return base ** unary(); }
        return base;
    }
    function postfix() {
        let value = primary();
        while (isOp('!')) {
            take();
            if (value < 0 || value > 170 || !Number.isInteger(value)) throw new Error('factorial needs 0–170');
            let product = 1;
            for (let n = 2; n <= value; n++) product *= n;
            value = product;
        }
        return value;
    }
    function primary() {
        const token = take();
        if (!token) throw new Error('incomplete');
        if (token.type === 'number') return token.value;
        if (token.type === 'op' && token.value === '(') {
            const value = expression();
            if (!isOp(')')) throw new Error('missing )');
            take();
            return value;
        }
        if (token.type === 'name' && token.value in CONSTANTS) return CONSTANTS[token.value];
        if (token.type === 'name' && token.value in FUNCTIONS) return FUNCTIONS[token.value](unary());
        throw new Error(`unknown ${token.value}`);
    }

    const value = expression();
    if (at !== tokens.length) throw new Error('unexpected input');
    return value;
}

// ---- Units -----------------------------------------------------------------------------------------

// name -> [dimension, factor to the base unit]; temperatures convert through functions below.
const UNITS = {};
function units(dimension, list) {
    for (const [names, factor] of list) for (const name of names.split(' ')) UNITS[name] = [dimension, factor];
}
units('length', [['mm millimeter millimeters millimetre millimetres', 0.001], ['cm centimeter centimeters', 0.01],
    ['m meter meters metre metres', 1], ['km kilometer kilometers kilometre kilometres', 1000],
    ['in inch inches', 0.0254], ['ft foot feet', 0.3048], ['yd yard yards', 0.9144], ['mi mile miles', 1609.344],
    ['nmi', 1852]]);
units('mass', [['mg milligram milligrams', 1e-6], ['g gram grams', 0.001], ['kg kilogram kilograms kilo kilos', 1],
    ['t tonne tonnes', 1000], ['oz ounce ounces', 0.028349523125], ['lb lbs pound pounds', 0.45359237],
    ['st stone stones', 6.35029318]]);
units('volume', [['ml milliliter milliliters millilitre', 0.001], ['cl', 0.01], ['dl', 0.1],
    ['l liter liters litre litres', 1], ['gal gallon gallons', 3.785411784], ['qt quart quarts', 0.946352946],
    ['pt pint pints', 0.473176473], ['cup cups', 0.2365882365], ['floz', 0.0295735295625],
    ['tbsp', 0.01478676478125], ['tsp', 0.00492892159375]]);
units('time', [['ms millisecond milliseconds', 0.001], ['s sec second seconds', 1], ['min minute minutes', 60],
    ['h hr hour hours', 3600], ['d day days', 86400], ['wk week weeks', 604800], ['y yr year years', 31557600]]);
units('data', [['bit bits', 0.125], ['b byte bytes', 1], ['kb', 1e3], ['mb', 1e6], ['gb', 1e9], ['tb', 1e12],
    ['kib', 1024], ['mib', 1024 ** 2], ['gib', 1024 ** 3], ['tib', 1024 ** 4]]);
units('speed', [['m/s', 1], ['km/h kmh kph', 1 / 3.6], ['mph', 0.44704], ['kn knot knots', 0.514444]]);
units('area', [['m2 sqm', 1], ['km2', 1e6], ['ha hectare hectares', 1e4], ['acre acres', 4046.8564224],
    ['ft2 sqft', 0.09290304]]);
units('temperature', [['c celsius °c', 'c'], ['f fahrenheit °f', 'f'], ['k kelvin', 'k']]);

function convertTemperature(value, from, to) {
    const kelvin = from === 'c' ? value + 273.15 : from === 'f' ? (value - 32) * 5 / 9 + 273.15 : value;
    return to === 'c' ? kelvin - 273.15 : to === 'f' ? (kelvin - 273.15) * 9 / 5 + 32 : kelvin;
}

// ---- Currency (European Central Bank reference rates, fetched at most once a day) --------------------

let rates = null; // {EUR: 1, USD: 1.08, ...}
let ratesDate = '';
let fetching = false;

function fetchRates(plugin) {
    if (fetching || !plugin.settings.get('currency')) return;
    let Soup;
    try {
        imports.gi.versions.Soup = '3.0';
        Soup = imports.gi.Soup;
    } catch (e) {
        return; // libsoup 3 is not installed: currency stays off
    }
    fetching = true;
    // A plain GET with no cookies, no location and nothing about the user.
    const session = new Soup.Session({user_agent: 'Stillo-Calculator/1'});
    const message = Soup.Message.new('GET', 'https://www.ecb.europa.eu/stats/eurofxref/eurofxref-daily.xml');
    session.send_and_read_async(message, GLib.PRIORITY_LOW, null, (s, result) => {
        fetching = false;
        try {
            const bytes = s.send_and_read_finish(result);
            const xml = new TextDecoder().decode(bytes.get_data());
            const found = {EUR: 1};
            for (const m of xml.matchAll(/currency='([A-Z]{3})' rate='([0-9.]+)'/g)) found[m[1]] = Number(m[2]);
            const day = xml.match(/time='([0-9-]+)'/);
            if (Object.keys(found).length > 5) {
                rates = found;
                ratesDate = day ? day[1] : '';
            }
        } catch (e) {
            printerr(`calculator: could not fetch exchange rates: ${e.message}`);
        }
    });
}

// ---- Turning a query into an answer ----------------------------------------------------------------

function format(value, decimals, grouping = false) {
    if (!Number.isFinite(value)) return null;
    if (value !== 0 && (Math.abs(value) >= 1e15 || Math.abs(value) < 1e-6)) return value.toExponential(decimals > 0 ? Math.min(decimals, 10) : 3);
    const rounded = Number(value.toFixed(decimals));
    return rounded.toLocaleString('en-US', {maximumFractionDigits: decimals, useGrouping: grouping});
}

// Returns {answer, detail} or null. `currency` is the rates table or null.
function solve(query, {decimals = 6, currency = null, grouping = false} = {}) {
    const text = query.trim().replace(/^=\s*/, '');
    const conversion = text.match(/^(.+?)\s*([a-z°/0-9]+)\s+(?:in|to|as|into)\s+([a-z°/0-9]+)$/);
    if (conversion) {
        let amount;
        try {
            amount = parse(conversion[1]);
        } catch (e) {
            amount = NaN;
        }
        const [from, to] = [conversion[2], conversion[3]];
        if (Number.isFinite(amount) && UNITS[from] && UNITS[to] && UNITS[from][0] === UNITS[to][0]) {
            const [dimension, a] = UNITS[from];
            const b = UNITS[to][1];
            const value = dimension === 'temperature' ? convertTemperature(amount, a, b) : amount * a / b;
            const answer = format(value, decimals, grouping);
            return answer && {answer: `${answer} ${to}`, detail: `${format(amount, decimals, grouping)} ${from} in ${to}`};
        }
        const [upFrom, upTo] = [from.toUpperCase(), to.toUpperCase()];
        if (Number.isFinite(amount) && currency && currency[upFrom] && currency[upTo]) {
            const value = amount / currency[upFrom] * currency[upTo];
            return {answer: `${format(Number(value.toFixed(2)), 2, grouping)} ${upTo}`,
                detail: `${format(amount, 2, grouping)} ${upFrom} at the ECB rate of ${ratesDate || 'today'}`};
        }
    }
    // Only treat it as a sum when it has a digit or constant and something to do, so "firefox" stays a search.
    if (!/[0-9]/.test(text) && !/\b(pi|tau)\b/.test(text)) return null;
    if (!/[-+*/^%()×÷!]|(sqrt|cbrt|abs|round|floor|ceil|exp|ln|log2?|a?sin|a?cos|a?tan|mod|pi|tau)\b/.test(text)) return null;
    let value;
    try {
        value = parse(text);
    } catch (e) {
        return null;
    }
    const answer = format(value, decimals, grouping);
    return answer && {answer, detail: text};
}

// ---- Self test --------------------------------------------------------------------------------------

function selfTest() {
    const cases = [
        ['1+2*3', '7'], ['(1+2)*3', '9'], ['2^10', '1024'], ['2**3', '8'], ['-2^2', '-4'], ['sqrt(16)', '4'],
        ['2pi', '6.283185'], ['10 mod 3', '1'], ['15% of 80', '12'], ['5!', '120'], ['1/3', '0.333333'],
        ['1,5*2', '3'], ['12 km in mi', '7.456454 mi'], ['100 c to f', '212 f'], ['1 gib in mb', '1073.741824 mb'],
        ['= 3 + 4', '7'], ['firefox', null], ['2024', null], ['1 +', null], ['10 usd in eur', '9.26 EUR'],
    ];
    const table = {EUR: 1, USD: 1.08};
    let failed = 0;
    for (const [query, expected] of cases) {
        const result = solve(query, {currency: table});
        const got = result ? result.answer : null;
        if (got !== expected) {
            printerr(`FAIL ${query}: expected ${expected}, got ${got}`);
            failed++;
        }
    }
    const grouped = [['1234567.5*1', '1,234,567.5'], ['1000 usd in eur', '925.93 EUR'], ['999+1', '1,000']];
    for (const [query, expected] of grouped) {
        const result = solve(query, {currency: table, grouping: true});
        if (!result || result.answer !== expected) {
            printerr(`FAIL grouped ${query}: expected ${expected}, got ${result && result.answer}`);
            failed++;
        }
    }
    print(failed ? `${failed} failed` : `all ${cases.length + grouped.length} passed`);
    return failed ? 1 : 0;
}

// ---- The plugin -------------------------------------------------------------------------------------

if (ARGV[0] === '--self-test') {
    imports.system.exit(selfTest());
}

const Stillo = imports.stillo;
const plugin = new Stillo.Plugin();
let last = new Map(); // result id -> answer, for Activate

plugin.search(terms => {
    const query = terms.join(' ');
    const result = solve(query, {decimals: plugin.settings.get('decimals', 6),
        currency: plugin.settings.get('currency') ? rates : null, grouping: plugin.settings.get('grouping', false)});
    if (!result) return [];
    last = new Map([['answer', result.answer]]);
    return [new Stillo.Result('answer', `= ${result.answer}`, `${result.detail} · Enter copies the result`,
        'accessories-calculator-symbolic')];
}, id => {
    const answer = last.get(id);
    if (!answer) return;
    if (!plugin.copy(answer.replace(/ [A-Za-z°/0-9]+$/, '')))
        plugin.notify('Could not copy the result', 'Install wl-clipboard (Wayland) or xclip (Xorg).');
});

plugin.onSettingsChanged(keys => {
    if (keys.includes('currency')) fetchRates(plugin);
});
fetchRates(plugin);
GLib.timeout_add_seconds(GLib.PRIORITY_LOW, 6 * 3600, () => {
    fetchRates(plugin);
    return GLib.SOURCE_CONTINUE;
});
plugin.run();
