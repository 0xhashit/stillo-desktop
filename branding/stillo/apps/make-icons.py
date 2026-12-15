#!/usr/bin/env python3
"""Draws the Stillo app icons: one SVG per app, all on the Stillo squircle.

Each icon shares the squircle of the Stillo mark (branding/stillo/final/stillo-icon.svg), the same soft
glyph shadow and a hairline edge that keeps it readable on light and dark panels. Backgrounds stay in
Stillo blue, neutral greys and graphite. Run it after changing a design; it rewrites the SVGs next to each
app's sources (where meson installs them from) and the preview sheet next to this script.

    branding/stillo/apps/make-icons.py            # icons, svg/ and png/ exports, preview.html
    branding/stillo/apps/make-icons.py --png      # also preview.png (needs chromium)
"""
import math
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..', '..'))
BRAND = os.path.join(ROOT, 'branding', 'stillo', 'final', 'stillo-icon.svg')
SQUIRCLE = re.search(r'<path d="(M100[^"]+)"', open(BRAND).read()).group(1)

# Background gradients, top to bottom, and the hairline colour that frames them.
BG = {
    'blue':     ('#3D9BFF', '#0066E0', 'rgba(0,40,110,.30)', 'rgba(255,255,255,.22)'),
    'light':    ('#FFFFFF', '#E3E6EB', 'rgba(20,30,50,.16)', 'rgba(255,255,255,.9)'),
    'silver':   ('#F4F5F7', '#C7CBD2', 'rgba(20,30,50,.20)', 'rgba(255,255,255,.85)'),
    'slate':    ('#66707E', '#2F353E', 'rgba(0,0,0,.35)',    'rgba(255,255,255,.20)'),
    'graphite': ('#3B3F46', '#15171B', 'rgba(0,0,0,.45)',    'rgba(255,255,255,.16)'),
    'night':    ('#2A3D6E', '#0A1026', 'rgba(0,0,0,.45)',    'rgba(255,255,255,.18)'),
}

SHADOW = {'dark': '#00122E', 'light': '#1B2A44'}


def frame(bg, body, shadow='dark', shadow_opacity=.28):
    top, bottom, edge, inner = BG[bg]
    return f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
<defs>
<linearGradient id="bg" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{top}"/><stop offset="1" stop-color="{bottom}"/></linearGradient>
<clipPath id="sq"><path d="{SQUIRCLE}"/></clipPath>
<filter id="sh" x="-20%" y="-20%" width="140%" height="160%"><feDropShadow dx="0" dy="1.6" stdDeviation="2" flood-color="{SHADOW[shadow]}" flood-opacity="{shadow_opacity}"/></filter>
{body.get('defs', '')}
</defs>
<path d="{SQUIRCLE}" fill="url(#bg)"/>
<g clip-path="url(#sq)">{body.get('under', '')}</g>
<g filter="url(#sh)">{body['glyph']}</g>
<g clip-path="url(#sq)" fill="none"><path d="{SQUIRCLE}" stroke="{edge}" stroke-width="1.6"/><path d="{SQUIRCLE}" stroke="{inner}" stroke-width="1" transform="translate(50 50.7) scale(.986) translate(-50 -50)"/></g>
</svg>
'''


def gear_path(cx, cy, teeth, r_out, r_in, tooth_frac=.42, bevel=.18):
    """A gear outline: teeth with slanted flanks between an outer and a root radius."""
    pts = []
    step = 2 * math.pi / teeth
    half_top = step * tooth_frac / 2
    half_root = step * (tooth_frac / 2 + bevel)
    for i in range(teeth):
        a = i * step - math.pi / 2
        for ang, r in ((a - half_root, r_in), (a - half_top, r_out), (a + half_top, r_out), (a + half_root, r_in)):
            pts.append((cx + r * math.cos(ang), cy + r * math.sin(ang)))
    return 'M' + ' L'.join(f'{x:.2f},{y:.2f}' for x, y in pts) + ' Z'


def stack(x, y, s, fill='#FFFFFF', opacities=(.38, .62, 1)):
    """The three stacked windows of the Stillo mark, in a 72x72 box at (x, y) scaled by s."""
    rects = [(36, 14, 50, 34, 9), (25, 29, 54, 37, 10), (14, 46, 58, 40, 11)]
    out = []
    for (rx, ry, w, h, r), o in zip(rects, opacities):
        out.append(f'<rect x="{x + (rx - 14) * s:.2f}" y="{y + (ry - 14) * s:.2f}" width="{w * s:.2f}" '
                   f'height="{h * s:.2f}" rx="{r * s:.2f}" fill="{fill}" opacity="{o}"/>')
    return ''.join(out)


ICONS = {}

# Files: a blue folder on light grey, the Stillo stack pressed into its front.
ICONS['org.stillo.Files'] = ('src/files', 'Files', frame('light', {
    'defs': '<linearGradient id="fb" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#2F8BF5"/><stop offset="1" stop-color="#0A5FD6"/></linearGradient>'
            '<linearGradient id="ff" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#6DB8FF"/><stop offset="1" stop-color="#2A86F2"/></linearGradient>',
    'glyph': '<path d="M17 30a6 6 0 0 1 6-6h17.5a6 6 0 0 1 4.6 2.2l2.6 3.2a4 4 0 0 0 3.1 1.5H77a6 6 0 0 1 6 6V72a6 6 0 0 1-6 6H23a6 6 0 0 1-6-6Z" fill="url(#fb)"/>'
             '<rect x="17" y="37" width="66" height="41" rx="6" fill="url(#ff)"/>'
             '<rect x="17.6" y="37.6" width="64.8" height="1.2" rx=".6" fill="#FFFFFF" opacity=".55"/>'
             + stack(38, 46, .33, opacities=(.35, .55, .85)),
}, shadow='light', shadow_opacity=.22))

# Terminal: a prompt on graphite, with a blue cursor.
ICONS['org.stillo.Terminal'] = ('src/terminal', 'Terminal', frame('graphite', {
    'under': '<rect x="0" y="0" width="100" height="19" fill="#FFFFFF" opacity=".06"/>'
             '<rect x="0" y="19" width="100" height=".8" fill="#000000" opacity=".35"/>'
             '<circle cx="14" cy="10" r="2.6" fill="#FFFFFF" opacity=".22"/><circle cx="22" cy="10" r="2.6" fill="#FFFFFF" opacity=".22"/><circle cx="30" cy="10" r="2.6" fill="#FFFFFF" opacity=".22"/>',
    'glyph': '<path d="M24 38l15 12-15 12" fill="none" stroke="#FFFFFF" stroke-width="7.5" stroke-linecap="round" stroke-linejoin="round"/>'
             '<rect x="45" y="58" width="26" height="7.5" rx="3.75" fill="#3D9BFF"/>',
}, shadow_opacity=.45))

# System Monitor: a live graph on graphite.
ICONS['org.stillo.Monitor'] = ('src/monitor', 'System Monitor', frame('graphite', {
    'defs': '<linearGradient id="ga" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#3D9BFF" stop-opacity=".75"/><stop offset="1" stop-color="#3D9BFF" stop-opacity="0"/></linearGradient>',
    'under': ''.join(f'<rect x="0" y="{y}" width="100" height=".8" fill="#FFFFFF" opacity=".08"/>' for y in (30, 50, 70))
             + ''.join(f'<rect x="{x}" y="0" width=".8" height="100" fill="#FFFFFF" opacity=".06"/>' for x in (30, 50, 70))
             + '<path d="M0 72 C10 70 14 58 22 60 S34 76 42 66 S52 34 60 36 S70 56 78 50 S90 28 100 30 V100 H0Z" fill="url(#ga)"/>',
    'glyph': '<path d="M14 70 C18 68 19 60 24 61 S35 74 42 66 S52 36 60 38 S70 56 77 50 S84 36 87 33" fill="none" stroke="#7CC0FF" stroke-width="5.5" stroke-linecap="round"/>'
             '<path d="M14 80 C24 78 30 82 40 79 S60 72 70 75 S82 74 87 72" fill="none" stroke="#FFFFFF" stroke-opacity=".55" stroke-width="3.5" stroke-linecap="round"/>'
             '<circle cx="87" cy="33" r="5" fill="#FFFFFF"/>',
}, shadow_opacity=.5))

# Settings: a graphite gear on silver, Stillo blue at its hub.
_gear = gear_path(50, 50, 12, 35, 28)
ICONS['org.stillo.Settings'] = ('src/settings', 'Settings', frame('silver', {
    'defs': '<linearGradient id="gg" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#6E7685"/><stop offset="1" stop-color="#3A404B"/></linearGradient>'
            '<linearGradient id="gh" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4FA5FF"/><stop offset="1" stop-color="#0066E0"/></linearGradient>'
            '<linearGradient id="gr" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#C9CED6"/><stop offset="1" stop-color="#EEF0F3"/></linearGradient>',
    'glyph': f'<path d="{_gear}" fill="url(#gg)"/>'
             '<circle cx="50" cy="50" r="20" fill="url(#gr)"/>'
             '<circle cx="50" cy="50" r="12.5" fill="url(#gh)"/>'
             '<circle cx="50" cy="50" r="5" fill="#FFFFFF" opacity=".9"/>',
}, shadow='light', shadow_opacity=.3))

# Screenshot: capture corners around a blue selection.
ICONS['org.stillo.Screenshot'] = ('src/screenshot', 'Screenshot', frame('light', {
    'defs': '<linearGradient id="sb" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4FA5FF"/><stop offset="1" stop-color="#0A66E0"/></linearGradient>',
    'glyph': '<g fill="none" stroke="#2A2F37" stroke-width="7" stroke-linecap="round" stroke-linejoin="round">'
             '<path d="M18 34V24a6 6 0 0 1 6-6h10"/><path d="M66 18h10a6 6 0 0 1 6 6v10"/>'
             '<path d="M82 66v10a6 6 0 0 1-6 6H66"/><path d="M34 82H24a6 6 0 0 1-6-6V66"/></g>'
             '<rect x="30" y="34" width="40" height="32" rx="7" fill="url(#sb)"/>'
             '<circle cx="50" cy="50" r="8" fill="none" stroke="#FFFFFF" stroke-width="3.6"/>'
             '<circle cx="50" cy="50" r="2.6" fill="#FFFFFF"/>',
}, shadow='light', shadow_opacity=.25))

# Backups: a turn of the clock around a stack of copies.
ICONS['org.stillo.Backup'] = ('src/backup', 'Backups', frame('blue', {
    'glyph': '<path d="M50 17.5A32.5 32.5 0 1 1 21.9 33.75" fill="none" stroke="#FFFFFF" stroke-width="7" stroke-linecap="round"/>'
             '<path d="M55.5 10.5 48.5 17.5 55.5 24.5" fill="none" stroke="#FFFFFF" stroke-width="7" stroke-linecap="round" stroke-linejoin="round"/>'
             + stack(50 - 36 * .44, 51 - 36 * .44, .44),
}))

# Drivers: a chip with a Stillo-blue die, on slate.
_pins = ''.join(f'<rect x="{x}" y="15" width="5" height="12" rx="2" fill="#D9DDE3"/><rect x="{x}" y="73" width="5" height="12" rx="2" fill="#D9DDE3"/>'
                for x in (32.5, 47.5, 62.5))
_pins += ''.join(f'<rect x="15" y="{y}" width="12" height="5" rx="2" fill="#D9DDE3"/><rect x="73" y="{y}" width="12" height="5" rx="2" fill="#D9DDE3"/>'
                 for y in (32.5, 47.5, 62.5))
ICONS['org.stillo.Drivers'] = ('data/drivers', 'Drivers', frame('slate', {
    'defs': '<linearGradient id="cb" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#F7F8FA"/><stop offset="1" stop-color="#C5CAD2"/></linearGradient>'
            '<linearGradient id="cd" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#5AB0FF"/><stop offset="1" stop-color="#0060DA"/></linearGradient>',
    'glyph': _pins + '<rect x="24" y="24" width="52" height="52" rx="9" fill="url(#cb)"/>'
             '<rect x="35" y="35" width="30" height="30" rx="5" fill="url(#cd)"/>'
             '<path d="M35 46 L46 35 H53 L35 53Z" fill="#FFFFFF" opacity=".28"/>',
}, shadow_opacity=.45))

# Agent: a sparkle with a soft glow on a night-blue field.
ICONS['org.stillo.Agent'] = ('src/agent', 'Stillo Agent', frame('night', {
    'defs': '<radialGradient id="ag" cx="50" cy="50" r="40" gradientUnits="userSpaceOnUse"><stop offset="0" stop-color="#3D9BFF" stop-opacity=".55"/><stop offset="1" stop-color="#3D9BFF" stop-opacity="0"/></radialGradient>'
            '<linearGradient id="as" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#FFFFFF"/><stop offset="1" stop-color="#A9D2FF"/></linearGradient>',
    'under': '<circle cx="50" cy="52" r="40" fill="url(#ag)"/>',
    'glyph': '<path d="M48 17c2.4 17.6 13.4 28.6 31 31-17.6 2.4-28.6 13.4-31 31-2.4-17.6-13.4-28.6-31-31 17.6-2.4 28.6-13.4 31-31Z" fill="url(#as)"/>'
             '<path d="M75 63c.9 6.6 5 10.7 11.6 11.6-6.6.9-10.7 5-11.6 11.6-.9-6.6-5-10.7-11.6-11.6 6.6-.9 10.7-5 11.6-11.6Z" fill="#7CC0FF"/>',
}, shadow_opacity=.5))

# Installer: the Stillo stack settling onto a drive.
ICONS['org.stillo.Installer'] = ('src/installer', 'Install Stillo', frame('light', {
    'defs': '<linearGradient id="id" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4A505A"/><stop offset="1" stop-color="#22262C"/></linearGradient>',
    'glyph': stack(50 - 36 * .56, 17, .56, fill='#1A7BF2', opacities=(.35, .6, 1))
             + '<rect x="16" y="66" width="68" height="19" rx="6" fill="url(#id)"/>'
             '<rect x="16.6" y="67.6" width="66.8" height="1.1" rx=".55" fill="#FFFFFF" opacity=".25"/>'
             '<circle cx="74" cy="76.5" r="2.6" fill="#3D9BFF"/>'
             '<rect x="24" y="75.3" width="30" height="2.4" rx="1.2" fill="#FFFFFF" opacity=".25"/>',
}, shadow='light', shadow_opacity=.22))

# Software Update: a down arrow in a ring, on Stillo blue lighter than Backups.
ICONS['org.stillo.Updates'] = ('data/updates', 'Software Update', frame('blue', {
    'under': '<rect width="100" height="100" fill="#FFFFFF" opacity=".08"/>',
    'glyph': '<circle cx="50" cy="50" r="30" fill="none" stroke="#FFFFFF" stroke-width="7"/>'
             '<path d="M50 34v28M38 51l12 12 12-12" fill="none" stroke="#FFFFFF" stroke-width="7" stroke-linecap="round" stroke-linejoin="round"/>',
}))


# Notes: a white page on light grey, a blue band at the top, ruled lines and a ticked checkbox.
ICONS['org.stillo.Notes'] = ('src/notes', 'Notes', frame('light', {
    'defs': '<linearGradient id="nb" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4FA5FF"/><stop offset="1" stop-color="#0A66E0"/></linearGradient>'
            '<clipPath id="np"><rect x="20" y="15" width="60" height="70" rx="9"/></clipPath>',
    'glyph': '<rect x="20" y="15" width="60" height="70" rx="9" fill="#FFFFFF"/>'
             '<rect x="20" y="15" width="60" height="15" fill="url(#nb)" clip-path="url(#np)"/>'
             '<rect x="20" y="15" width="60" height="70" rx="9" fill="none" stroke="#1B2A44" stroke-opacity=".10" stroke-width="1"/>'
             '<circle cx="32" cy="44" r="5.2" fill="url(#nb)"/>'
             '<path d="M29.4 44.1l1.9 1.9 3.5-3.7" fill="none" stroke="#FFFFFF" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"/>'
             '<rect x="42" y="41.6" width="28" height="4.8" rx="2.4" fill="#2A2F37" opacity=".78"/>'
             '<rect x="28" y="56" width="42" height="4.4" rx="2.2" fill="#2A2F37" opacity=".28"/>'
             '<rect x="28" y="66" width="34" height="4.4" rx="2.2" fill="#2A2F37" opacity=".28"/>'
             '<rect x="28" y="76" width="22" height="4.4" rx="2.2" fill="#2A2F37" opacity=".18"/>',
}, shadow='light', shadow_opacity=.22))

def write_icons():
    for name, (folder, _label, svg) in ICONS.items():
        path = os.path.join(ROOT, folder, name + '.svg')
        with open(path, 'w') as f:
            f.write(svg)
        print('wrote', os.path.relpath(path, ROOT))
        # Copies and PNG exports for the website, slides and stores.
        os.makedirs(os.path.join(HERE, 'svg'), exist_ok=True)
        os.makedirs(os.path.join(HERE, 'png'), exist_ok=True)
        with open(os.path.join(HERE, 'svg', name + '.svg'), 'w') as f:
            f.write(svg)
        for size in (64, 128, 256, 512, 1024):
            subprocess.run(['rsvg-convert', '-w', str(size), '-h', str(size), '-o',
                            os.path.join(HERE, 'png', f'{name}-{size}.png'), path], check=True)


def write_sheet(png=False):
    sizes = (16, 24, 32, 48, 64, 128, 256)
    rows = []
    for name, (folder, label, _svg) in ICONS.items():
        rel = os.path.relpath(os.path.join(ROOT, folder, name + '.svg'), HERE)
        cells = ''.join(f'<img src="{rel}" width="{s}" height="{s}">' for s in sizes)
        rows.append(f'<div class="row"><div class="name"><b>{label}</b><span>{name}</span></div><div class="sizes">{cells}</div></div>')
    grid = ''.join(f'<figure><img src="{os.path.relpath(os.path.join(ROOT, f, n + ".svg"), HERE)}" width="128" height="128">'
                   f'<figcaption>{l}</figcaption></figure>' for n, (f, l, _s) in ICONS.items())
    html = f'''<!DOCTYPE html><html><head><meta charset="utf-8"><title>Stillo app icons</title><style>
body{{margin:0;font:14px Inter,system-ui,sans-serif;background:#F2F3F5;color:#1D1F23}}
h1{{font-weight:600;font-size:22px;margin:0 0 4px}} p.sub{{margin:0 0 22px;color:#6B7280}}
section{{padding:32px 40px}} section.dark{{background:#1C1E22;color:#EDEFF2}} section.dark p.sub{{color:#9AA1AC}}
.dock{{display:flex;gap:26px;flex-wrap:wrap}} figure{{margin:0;text-align:center;width:128px}}
figcaption{{margin-top:8px;font-size:13px}}
.row{{display:flex;align-items:center;gap:24px;padding:10px 0;border-bottom:1px solid rgba(127,127,127,.18)}}
.name{{width:200px;display:flex;flex-direction:column}} .name span{{font-size:11px;opacity:.55}}
.sizes{{display:flex;align-items:flex-end;gap:22px}}
.wall{{background:linear-gradient(135deg,#7FA6D9,#C9D3E2 60%,#9AA6B8)}}
</style></head><body>
<section><h1>Stillo app icons</h1><p class="sub">One family on the Stillo squircle: Stillo blue, neutral greys and graphite.</p><div class="dock">{grid}</div></section>
<section class="dark"><h1>On a dark panel</h1><p class="sub">Same icons, dark theme.</p><div class="dock">{grid}</div></section>
<section class="wall"><h1>On a wallpaper</h1><p class="sub">As the dock shows them.</p><div class="dock">{grid}</div></section>
<section><h1>Sizes, light</h1><p class="sub">16, 24, 32, 48, 64, 128 and 256 px.</p>{''.join(rows)}</section>
<section class="dark"><h1>Sizes, dark</h1><p class="sub">16, 24, 32, 48, 64, 128 and 256 px.</p>{''.join(rows)}</section>
</body></html>'''
    sheet = os.path.join(HERE, 'preview.html')
    with open(sheet, 'w') as f:
        f.write(html)
    print('wrote', os.path.relpath(sheet, ROOT))
    if png:
        out = os.path.join(HERE, 'preview.png')
        subprocess.run(['chromium', '--headless', '--no-sandbox', '--disable-gpu', '--hide-scrollbars',
                        '--force-device-scale-factor=2', '--window-size=1900,4200', '--screenshot=' + out,
                        'file://' + sheet], check=True, stderr=subprocess.DEVNULL)
        print('wrote', os.path.relpath(out, ROOT))


if __name__ == '__main__':
    write_icons()
    write_sheet(png='--png' in sys.argv)
