"""The GTK themes (data/themes/meson.build) and the C table (src/core/palette.h) hold the same colors, every theme
is readable, and an Arch build that enables all features keeps the Stillo default."""
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
colors = lambda text: re.findall(r"#[0-9a-f]{6}", text)
table = {}
for _, name, light, dark in re.findall(r'\{"(\w+)", "(\w+)", "\w+",\s*\{(.*?)\},\s*\{(.*?)\}\}',
                                       (root / "src/core/palette.h").read_text(), re.S):
    prefix = "" if name == "Stillo" else name + "-"
    table[prefix + "Light"], table[prefix + "Dark"] = colors(light), colors(dark)
themes = {tone: colors(row) for tone, row in
          re.findall(r"^  '([\w-]+)': \[(.*)\],$", (root / "data/themes/meson.build").read_text(), re.M)}
assert len(table) >= 2 and all(len(c) == 8 for c in table.values())
assert table == themes, "palette.h and data/themes/meson.build differ"


def luminance(color):
    parts = [int(color[i:i + 2], 16) / 255 for i in (1, 3, 5)]
    r, g, b = (p / 12.92 if p <= 0.03928 else ((p + 0.055) / 1.055) ** 2.4 for p in parts)
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def contrast(a, b):
    high, low = sorted((luminance(a), luminance(b)), reverse=True)
    return (high + 0.05) / (low + 0.05)


for tone, (background, surface, view, ink, muted, border, accent, on_accent) in table.items():
    for paper in (background, surface, view):
        assert contrast(ink, paper) >= 7, f"{tone}: text on {paper}"
        assert contrast(muted, paper) >= 4, f"{tone}: secondary text on {paper} {contrast(muted, paper):.2f}"
    assert contrast(accent, on_accent) >= 3.5, f"{tone}: text on the accent {contrast(accent, on_accent):.2f}"
    assert contrast(accent, view) >= 3, f"{tone}: accent on {view} {contrast(accent, view):.2f}"

option = re.search(r"option\('ubuntu_theme', type: '(\w+)'", (root / "meson.options").read_text())
assert option and option[1] == "combo", "a feature option would follow --auto-features on Arch"
