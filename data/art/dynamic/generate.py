#!/usr/bin/env python3
"""Draws Stillo's own dynamic wallpaper sets: the same landscape at several times of day.

The pictures are made entirely by this script (no photographs or outside artwork), so they carry
Stillo's licence and are dedicated to the public domain (CC0). Needs Python 3 with numpy and Pillow.

    ./generate.py [--width 3840] [--height 2160] [--only hills|dunes] [--out DIR]

The output is committed; run this again only to change the art. The XML descriptions that time the
pictures are data/art/dynamic/*.xml.in, filled in by Meson with the install path.
"""
import argparse
import math
import os

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))


def hex_rgb(h):
    h = h.lstrip('#')
    return np.array([int(h[i:i + 2], 16) / 255 for i in (0, 2, 4)], dtype=np.float32)


def mix(a, b, t):
    return a + (b - a) * t


def smooth(t):
    t = np.clip(t, 0, 1)
    return t * t * (3 - 2 * t)


def blur(values, radius):
    radius = max(1, int(radius))
    k = np.exp(-np.linspace(-2.5, 2.5, 2 * radius + 1) ** 2)
    k /= k.sum()
    padded = np.pad(values, radius, mode='edge')
    return np.convolve(padded, k, mode='valid').astype(np.float32)


def ridge(width, seed, octaves, base, amplitude, roughness=0.5, sharp=False):
    """A ridge line: heights (0 = top of picture, 1 = bottom) across the picture."""
    rng = np.random.default_rng(seed)
    x = np.linspace(0, 1, width, dtype=np.float32)
    h = np.zeros(width, dtype=np.float32)
    amp, freq = 1.0, 1.5
    for _ in range(octaves):
        phase = rng.uniform(0, 2 * math.pi)
        wave = np.sin(2 * math.pi * freq * x + phase)
        if sharp:
            wave = 1 - 2 * np.abs(np.sin(math.pi * freq * x + phase / 2))
        h += amp * wave
        amp *= roughness
        freq *= 2.03
    h = (h - h.min()) / (h.max() - h.min() + 1e-6)
    return base - amplitude * h


# Times of day: sky top, sky at the horizon, sun glow, sun position (x across, elevation in picture height
# units above the horizon; negative is below it), how much night (stars, moon), light on the land, haze.
TIMES = {
    'night': dict(top='#070b1c', horizon='#18244a', glow='#2a3a6e', sun=(0.5, -0.6), night=1.0, light=0.10, haze='#1b2648'),
    'dawn': dict(top='#1a2550', horizon='#d9907a', glow='#f2a27c', sun=(0.18, -0.05), night=0.45, light=0.30, haze='#7a6487'),
    'sunrise': dict(top='#4769b3', horizon='#ffcf96', glow='#ffb36b', sun=(0.20, 0.035), night=0.0, light=0.55, haze='#d7a99a'),
    'morning': dict(top='#3f86d8', horizon='#cfe4f3', glow='#fff3d8', sun=(0.27, 0.42), night=0.0, light=0.85, haze='#b9d3e8'),
    'noon': dict(top='#2f78d0', horizon='#d6eaf7', glow='#ffffff', sun=(0.52, 0.62), night=0.0, light=1.0, haze='#bdd7ec'),
    'afternoon': dict(top='#3d7fcc', horizon='#efe0c4', glow='#fff0cc', sun=(0.72, 0.36), night=0.0, light=0.90, haze='#d2d1c6'),
    'sunset': dict(top='#33397a', horizon='#ff8748', glow='#ff9a52', sun=(0.80, 0.03), night=0.0, light=0.50, haze='#c0736a'),
    'dusk': dict(top='#10163a', horizon='#6d4878', glow='#a0587a', sun=(0.84, -0.07), night=0.6, light=0.20, haze='#3e3762'),
}


def sky(w, h, t, horizon_y):
    y = np.linspace(0, 1, h, dtype=np.float32)[:, None]
    top, hor = hex_rgb(t['top']), hex_rgb(t['horizon'])
    # Most of the colour change happens near the horizon.
    k = smooth((y / horizon_y) ** 2.2)[..., None]
    img = mix(top, hor, k) * np.ones((h, w, 1), dtype=np.float32)
    sx, se = t['sun']
    # Elevation is a share of the sky's height above the horizon.
    cx, cy = sx * w, horizon_y * (1 - se) * h
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    d = np.sqrt((xx - cx) ** 2 + ((yy - cy) * 1.15) ** 2) / h
    glow = hex_rgb(t['glow'])
    # A wide glow along the horizon, stronger the lower the sun.
    low = max(0.0, 1 - abs(se) / 0.35)
    wide = np.exp(-(d / 0.55) ** 2) * (0.35 + 0.45 * low)
    near = np.exp(-(d / 0.09) ** 2) * (0.5 if se > -0.02 else 0.15)
    img = img + (glow - img) * np.clip(wide + near, 0, 1)[..., None] * 0.85
    if se > -0.03:
        r = 0.028
        round_d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) / h
        disk = smooth((r - round_d) / 0.004) * (yy < horizon_y * h)
        img = mix(img, np.array([1.0, 0.98, 0.92], dtype=np.float32) if se > 0.2 else glow * 0.3 + 0.7, disk[..., None])
    return img


def stars_and_moon(img, t, horizon_y, seed):
    h, w, _ = img.shape
    n = t['night']
    if n <= 0:
        return img
    rng = np.random.default_rng(seed)
    count = int(w * h / 2600)
    xs = rng.integers(0, w, count)
    ys = (rng.random(count) ** 1.6 * horizon_y * h * 0.95).astype(int)
    b = rng.random(count) ** 3 * n
    img[ys, xs] = np.clip(img[ys, xs] + b[:, None] * 0.9, 0, 1)
    big = b > 0.5 * n
    for dx, dy in ((1, 0), (0, 1), (-1, 0), (0, -1)):
        yy, xx = np.clip(ys[big] + dy, 0, h - 1), np.clip(xs[big] + dx, 0, w - 1)
        img[yy, xx] = np.clip(img[yy, xx] + b[big, None] * 0.35, 0, 1)
    # The moon, high on the left.
    cx, cy, r = 0.24 * w, 0.20 * h, 0.022 * h
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    glow = np.exp(-(d / (r * 7)) ** 2) * 0.22 * n
    img += np.array([0.55, 0.62, 0.8], dtype=np.float32) * glow[..., None]
    lit = smooth((r - d) / 1.5) * (1 - smooth((r * 0.95 - np.sqrt((xx - cx - r * 0.45) ** 2 + (yy - cy + r * 0.1) ** 2)) / 1.5))
    img[:] = mix(img, np.array([0.93, 0.93, 0.86], dtype=np.float32), (lit * n)[..., None])
    return img


def hills(w, h, name, seed=7):
    t = TIMES[name]
    horizon = 0.70
    img = sky(w, h, t, horizon)
    img = stars_and_moon(img, t, horizon, seed + 1)
    haze = hex_rgb(t['haze'])
    light = t['light']
    land = [hex_rgb(c) for c in ('#6f88a8', '#56708f', '#3f5873', '#2c4157', '#1d2d3c', '#121e28')]
    sun_x = t['sun'][0]
    y = np.arange(h, dtype=np.float32)[:, None] / h
    xs = np.linspace(0, 1, w, dtype=np.float32)
    layers = [
        ridge(w, seed + 10, 7, 0.56, 0.20, 0.55, sharp=True),
        ridge(w, seed + 11, 6, 0.60, 0.15, 0.5, sharp=True),
        ridge(w, seed + 12, 6, 0.645, 0.12, 0.5),
        ridge(w, seed + 13, 5, 0.675, 0.09, 0.45),
        ridge(w, seed + 14, 5, 0.70, 0.06, 0.45),
    ]
    for i, top in enumerate(layers):
        depth = i / (len(layers) - 1)  # 0 far, 1 near
        base = land[i] * (0.25 + 0.75 * light)
        # Far ridges fade into the haze; every ridge sinks into mist at its foot.
        col = mix(haze, base, 0.30 + 0.62 * depth)
        mask = smooth((y - top[None, :]) * h / 1.4)
        # Mist pools below a smooth line under the peaks, so that it does not follow every crag.
        floor = blur(top, w // 25)[None, :] + 0.02
        below = np.clip((y - floor) / 0.10, 0, 1)
        mist = smooth(below) * (0.55 - 0.35 * depth)
        shade = col[None, None, :] * (1 - 0.18 * smooth(below)[..., None])
        # The side facing the sun catches a little light.
        # The side facing the sun catches a little light near the crest, fading down the slope.
        slope = blur(np.gradient(top) * w, w // 60)[None, :] * (h / w)
        facing = np.clip(-np.tanh(slope * 2.5) * np.tanh((sun_x - xs) * 8)[None, :], 0, 1) * 0.10 * light * (1 - depth * 0.5)
        crest = np.exp(-np.clip(y - top[None, :], 0, None) / 0.025)
        shade = shade + (facing * crest)[..., None] * hex_rgb(t['glow'])
        layer = mix(shade, haze[None, None, :], mist[..., None])
        img = mix(img, layer, mask[..., None])
    # A still lake reflects the scene above the shore.
    shore = int(horizon * h + 0.02 * h)
    reflect = img[shore - 1::-1][: h - shore]
    rows = reflect.shape[0]
    ry = np.arange(rows, dtype=np.float32)[:, None, None] / rows
    rng = np.random.default_rng(seed + 5)
    ripple = (np.sin(np.arange(rows)[:, None] * 0.9 + rng.random((rows, 1)) * 6) * 0.5 + 0.5).astype(np.float32)
    water = reflect * (0.72 - 0.25 * ry) + haze * 0.10
    water = water * (0.96 + 0.06 * ripple[..., None])
    img[shore:shore + rows] = water
    # A soft line where water meets land.
    img[shore - 2:shore + 2] *= 0.85
    return img


def dune_profile(w, seed, base, amp, waves):
    rng = np.random.default_rng(seed)
    x = np.linspace(0, 1, w, dtype=np.float32)
    h = np.zeros(w, dtype=np.float32)
    for k in range(waves):
        f = rng.uniform(0.8, 2.6) * (k + 1) ** 0.6
        p = rng.uniform(0, 1)
        a = rng.uniform(0.5, 1.0) / (k + 1)
        # A dune is steep on its lee side: a sawtooth smoothed into a curve.
        s = ((x * f + p) % 1.0)
        prof = np.where(s < 0.62, (s / 0.62) ** 1.5, ((1 - s) / 0.38) ** 1.2)
        h += a * prof
    h = (h - h.min()) / (h.max() - h.min() + 1e-6)
    top = base - amp * h
    # Slope in picture units, softened so that a crest turns from light to shadow over a few pixels.
    return top, blur(np.gradient(top) * w, w // 60)


def dunes(w, h, name, seed=21):
    t = TIMES[name]
    horizon = 0.62
    img = sky(w, h, t, horizon)
    img = stars_and_moon(img, t, horizon, seed + 1)
    haze = hex_rgb(t['haze'])
    light = t['light']
    sand_lit = hex_rgb('#e9b07a')
    sand_shadow = hex_rgb('#9a5a43')
    glow = hex_rgb(t['glow'])
    sun_x, sun_e = t['sun']
    y = np.arange(h, dtype=np.float32)[:, None] / h
    xs = np.linspace(0, 1, w, dtype=np.float32)
    specs = [(0.60, 0.05, 4), (0.66, 0.08, 4), (0.74, 0.11, 3), (0.86, 0.15, 3), (1.02, 0.20, 2)]
    for i, (base, amp, waves) in enumerate(specs):
        depth = i / (len(specs) - 1)
        top, slope = dune_profile(w, seed + 30 + i, base, amp, waves)
        mask = smooth((y - top[None, :]) * h / 1.2)
        # Light from the sun's side: the face turned towards the sun is lit, the lee side in shadow.
        toward = np.tanh((sun_x - xs) * 6)
        facing = (0.5 - 0.5 * np.tanh(slope * 4 / (amp + 0.05)) * toward)[None, :]
        below = np.clip((y - blur(top, w // 30)[None, :]) / (amp + 0.08), 0, 1)
        # Light and shadow are strongest just under a crest and even out further down the slope.
        crest = np.exp(-np.clip(y - top[None, :], 0, None) / (amp * 0.5 + 0.01))
        facing = 0.55 + (facing - 0.55) * crest
        lit = mix(sand_shadow, sand_lit, facing[..., None])
        warm = mix(lit, glow * 0.6 + lit * 0.4, max(0.0, 1 - abs(sun_e) / 0.3) * 0.45)
        col = warm * (0.16 + 0.84 * light) * (1 - 0.25 * below[..., None])
        col = mix(haze, col, 0.40 + 0.60 * depth)
        # Ripples on the near dunes.
        if depth > 0.5:
            rip = np.sin((y * h * 0.35 + xs[None, :] * w * 0.08 + np.sin(xs[None, :] * 9) * 18)) * 0.5 + 0.5
            col = col * (0.97 + 0.04 * rip[..., None])
        img = mix(img, col, mask[..., None])
    return img


def save(img, path, w, h):
    rng = np.random.default_rng(1)
    # A little dither keeps the sky gradients from banding.
    noise = (rng.random(img.shape, dtype=np.float32) - 0.5) / 255 * 1.5
    out = np.clip((img + noise) * 255 + 0.5, 0, 255).astype(np.uint8)
    Image.fromarray(out).save(path, quality=88, optimize=True, progressive=True, subsampling=0)
    print(path, os.path.getsize(path) // 1024, 'KiB')


SETS = {
    'hills': (hills, ['night', 'dawn', 'sunrise', 'morning', 'noon', 'afternoon', 'sunset', 'dusk']),
    'dunes': (dunes, ['night', 'dawn', 'sunrise', 'noon', 'afternoon', 'sunset', 'dusk']),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--width', type=int, default=3840)
    ap.add_argument('--height', type=int, default=2160)
    ap.add_argument('--only')
    ap.add_argument('--out', default=HERE)
    args = ap.parse_args()
    for name, (draw, times) in SETS.items():
        if args.only and args.only != name:
            continue
        folder = os.path.join(args.out, name)
        os.makedirs(folder, exist_ok=True)
        for time in times:
            save(draw(args.width, args.height, time), os.path.join(folder, f'{name}-{time}.jpg'), args.width, args.height)


if __name__ == '__main__':
    main()
