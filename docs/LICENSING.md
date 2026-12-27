# Can Stillo be licensed Apache-2.0?

Yes, every package can be. No code was copied or ported from copyleft (GPL or LGPL) projects into the source tree.
A few files carry other permissive licenses, and their notices must stay. Some libraries the programs link
against are copyleft, which limits how the built binaries can be combined, but not the license of the source.
Checked 2026-12-13. This is a careful reading, not legal advice.

## What was checked

- The tree for licence headers, copyright lines and phrases such as "ported from", "copied from" or "based on".
- Vendored files, third-party data, icons, artwork and themes.
- The library each built binary links (`readelf` NEEDED, mapped to Arch packages and their `License` fields).
- The origins mentioned in memory and commit history: the traash terminal features, FlintVM, Nautilus-like behaviour.

## Per package

| Package | Apache-2.0? | Notes |
|---|---|---|
| stillo (desktop) | Yes | Keep the MIT/HPND notices of the four wlroots protocol XML files. The installed `Stillo-*-adwaita.css` is generated at build time from GTK's Adwaita stylesheet, so that one installed file stays LGPL-2.1-or-later (the generator script is ours). The binary links libayatana-appindicator, which Arch labels GPL-3.0-only. Apache-2.0 code may be combined with GPL-3.0 code, so that binary as distributed follows GPL-3.0 terms. The GitHub Accounts plugin's icons are GitHub Octicons (MIT, keep the notice), and the GitHub mark is GitHub's trademark |
| stillo-greeter | Yes | Links only LGPL and permissive libraries |
| stillo-calendar | Yes | Same |
| stillo-updates | Yes | Same |
| stillo-terminal | Yes | The features came from traash, your own project, which is itself Apache-2.0. No traash code from `third_party/` was taken. The colour themes reproduce Catppuccin, Dracula, GitHub, Gruvbox, Nord, One Dark, Rosé Pine, Solarized and Tokyo Night; all of these are MIT-licensed schemes, so credit them in a NOTICE file |
| stillo-files | Yes | Behaves like Nautilus in places but contains no Nautilus code. It links poppler-glib (GPL-2.0 or GPL-3.0). That is fine through GPL-3.0, so the binary as distributed follows GPL-3.0 terms |
| stillo-monitor | Yes | Nothing to note |
| stillo-mail | Yes | Links WebKitGTK, GPGME, libsecret and gspell (LGPL) as shared libraries. Provider logos are listed in NOTICE |
| stillo-backup | Yes | Calls restic (BSD) as a separate program |
| stillo-agent | Yes | FlintVM is only started as a separate program, so its license does not reach Stillo. WebKitGTK and the other linked libraries are LGPL or permissive |
| stillo-drivers | Yes | Python scripts and data only |
| stillo-desktop, stillo-keyring | Yes | No code. The keyring package is CC0 |
| stillo-linux (ISO repo) | Mostly | `iso/profiledef.sh` and `airootfs/etc/mkinitcpio.conf.d/archiso.conf` are adapted from archiso's releng profile, which is GPL-3.0-or-later. Keep those two files under GPL-3.0-or-later, or rewrite them. The boot files are copied from the installed archiso at build time, not stored in the repository |

Artwork: the dynamic wallpapers are drawn by `generate.py` (CC0, said in `data/art/dynamic/README.md`). The five
companion wallpapers were generated with OpenAI ImageGen for Stillo. The app icons come from `make-icons.py`.

## Why linking does not block Apache-2.0

The source code's license is your choice. Copyleft libraries only matter when someone distributes a binary that
links them:

- **LGPL libraries** (GTK, GLib, VTE, libsecret, libnm, GStreamer, WebKitGTK, libheif, gtk-layer-shell and others):
  dynamic linking is allowed from code under any license.
- **GPL-3.0 libraries** (poppler through its GPL-3.0 option, libayatana-appindicator per Arch's label): Apache-2.0
  is compatible with GPL-3.0 in one direction, so the binary as distributed follows GPL-3.0. Your source stays
  Apache-2.0 and can be reused under Apache-2.0 elsewhere.
- **GPL-2.0-only** would be a real conflict with Apache-2.0, because of its patent terms. Nothing linked is
  GPL-2.0-only: poppler also offers GPL-3.0, and Linux-PAM is BSD-3-Clause or GPL.
- Programs only started or called over D-Bus (restic, greetd, flint, accountsservice, mhwd and others) are separate
  works.

## Adopted 2026-12-13

Mathias chose Apache-2.0. `LICENSE` and `NOTICE` are at the top of the tree, `repos/export` copies both into every
repository, and every package installs `NOTICE` in `/usr/share/licenses/<package>/`.

## What adopting it involved

1. Put the Apache-2.0 `LICENSE` text in each repository.
2. Add a `NOTICE` that lists: the wlroots protocol XMLs (MIT/HPND, authors as in their `<copyright>` blocks),
   GitHub Octicons (MIT), the terminal colour schemes (MIT, by project), and that the generated Adwaita CSS is
   LGPL-2.1-or-later from GTK.
3. Package `license=` values: `Apache-2.0` for most packages; `stillo` gets `Apache-2.0 AND LGPL-2.1-or-later`
   because of the generated Adwaita CSS.
4. `packaging/aur/refresh --license Apache-2.0 --email ...` fills in the AUR folders. Fix stillo's own entry by hand.

GPL-3.0-or-later would also work and would keep forks open. Apache-2.0 makes it easier for others to reuse parts,
for example the plugin kit, in projects under any license.
