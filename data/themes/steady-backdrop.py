#!/usr/bin/env python3
"""Make GTK 3's Adwaita stylesheet look the same in focused and unfocused windows.

Usage: steady-backdrop.py GTK3-LIBRARY RESOURCE-PATH OUTPUT

Reads the Adwaita stylesheet compiled into libgtk-3, drops every selector that applies
only to unfocused (:backdrop) widgets, and turns :not(:backdrop) into an unconditional
match. Asset URLs are pointed back at GTK's own resources. Stillo's theme imports the
result instead of Adwaita, so a window that loses focus keeps its colours.
"""
import re
import subprocess
import sys


def split_top(text, sep):
    """Split on sep outside parentheses."""
    parts, depth, start = [], 0, 0
    for i, ch in enumerate(text):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch == sep and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    parts.append(text[start:])
    return parts


def blocks(css):
    """Yield (prelude, body) for each top-level block and (text, None) for statements."""
    i, n = 0, len(css)
    while i < n:
        brace = css.find("{", i)
        semi = css.find(";", i)
        if brace < 0 and semi < 0:
            if css[i:].strip():
                yield css[i:], None
            return
        if semi >= 0 and (brace < 0 or semi < brace):  # @define-color and friends
            yield css[i:semi + 1], None
            i = semi + 1
            continue
        depth, j = 0, brace
        while j < n:
            if css[j] == "{":
                depth += 1
            elif css[j] == "}":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        yield css[i:brace], css[brace:j + 1]
        i = j + 1


def steady(css, base):
    css = re.sub(r"/\*.*?\*/", "", css, flags=re.S)
    css = re.sub(r'url\("assets/', f'url("resource://{base}/assets/', css)
    out = []
    for prelude, body in blocks(css):
        prelude = prelude.strip()
        if body is None:
            out.append(prelude)
            continue
        if prelude.startswith("@"):
            out.append(f"{prelude} {body}")
            continue
        kept = []
        for selector in split_top(prelude, ","):
            selector = selector.replace(":not(:backdrop)", "").strip()
            if ":backdrop" not in selector and selector:
                kept.append(selector)
        if kept:
            out.append(f"{', '.join(kept)} {body}")
    return "\n".join(out) + "\n"


def main():
    library, resource, output = sys.argv[1:4]
    css = subprocess.run(["gresource", "extract", library, resource], check=True,
                         capture_output=True, text=True).stdout
    if ":backdrop" not in css:
        sys.exit(f"{resource} in {library} does not look like the Adwaita stylesheet")
    with open(output, "w", encoding="utf-8") as f:
        f.write(f"/* Generated from {resource} by steady-backdrop.py. Do not edit. */\n")
        f.write(steady(css, resource.rsplit("/", 1)[0]))


if __name__ == "__main__":
    main()
