# AUR packages

One folder per AUR package, ready to copy into its AUR git repository. Nothing here has been pushed or published.

| AUR package (pkgbase) | Packages it makes | Builds from |
|---|---|---|
| `stillo-git` | `stillo-git`, `stillo-greeter-git`, `stillo-calendar-git` | github.com/0xhashit/stillo-desktop |
| `stillo-terminal-git` | `stillo-terminal-git` | github.com/0xhashit/stillo-terminal |
| `stillo-files-git` | `stillo-files-git` | github.com/0xhashit/stillo-files |
| `stillo-monitor-git` | `stillo-monitor-git` | github.com/0xhashit/stillo-monitor |
| `stillo-backup-git` | `stillo-backup-git` | github.com/0xhashit/stillo-backup |
| `stillo-agent-git` | `stillo-agent-git` | github.com/0xhashit/stillo-agent |
| `stillo-drivers-git` | `stillo-drivers-git` (arch `any`) | github.com/0xhashit/stillo-drivers |
| `stillo-desktop` | `stillo-desktop` (metapackage, no files) | nothing |

Choices made:

- **-git packages first.** No repository has a release tag yet, so a release package (a fixed tarball with a checksum)
  has nothing to point at. Each -git package `provides` and `conflicts` with its plain name (`stillo`,
  `stillo-files`, ...), so dependencies and `stillo-desktop` work with them now and with release packages later.
- **No version pins.** `stillo-desktop` and every cross-package dependency use bare names, so one package can update
  without breaking the others.
- **pkgver** is `<meson version>.r<commit count>.g<short hash>`, the usual -git form (not the build time).
- **stillo-updates is left out.** It is Stillo Linux's own updater and does nothing useful on plain Arch.
- **Services are not turned on by install scripts.** Arch packages must not enable services. stillo-backup and
  stillo-drivers print the `systemctl enable` lines instead (Stillo Linux's own packages still enable them).
- **No `replaces=fagran`.** Nobody outside beast ever had a `fagran` package.

## Checked on beast (2026-12-13)

- Every folder builds with makepkg against the local checkouts in `~/source/stillo-repos` (same commits as GitHub;
  the GitHub URL was swapped for `file://` in a scratch copy). The file lists match the local `packaging/arch`
  packages exactly, apart from stillo-updates.
- No file is in two packages. `pacman -U --print` resolves all of them together.
- Every library the binaries link is owned by a listed dependency (that check found `poppler-glib` was only an
  optional dependency of stillo-files although it links it; fixed here and in `packaging/arch` and the
  stillo-files repo's PKGBUILD).
- Every dependency is in the official repositories. `claude-code`, `valent` and `wvkbd` are optional and come from the AUR.
- A quick scan of the seven repositories' tracked files found no API keys, tokens, private keys or your e-mail.
- Not done: namcap (not installed on beast) and a clean-chroot build (devtools not installed).

## To publish

1. The license is Apache-2.0 (filled in). Export and push the repositories so each has `LICENSE` and `NOTICE`; the
   PKGBUILDs install `NOTICE` from the source.
2. Fill in your AUR e-mail (shown publicly in every PKGBUILD):

       packaging/aur/refresh --email you@example.org

3. **Make the seven source repositories public**: stillo-desktop, stillo-terminal, stillo-files, stillo-monitor,
   stillo-backup, stillo-agent, stillo-drivers (stillo-linux is not needed). AUR helpers clone them anonymously.
   Before that, look through what stillo-desktop carries, because it becomes public too, including its history:
   `AGENTS.md`, `IMPLEMENTATION_PLAN.md`, `skills/`, `vm/` and the `profile-borders-*.png` screenshots.
4. Optional checks: `sudo pacman -S namcap devtools`, then `namcap */PKGBUILD` and
   `extra-x86_64-build` in each folder for a clean-chroot build.
5. Create an AUR account at https://aur.archlinux.org/register and add an SSH public key under My Account.
6. For each folder (any order):

       git clone ssh://aur@aur.archlinux.org/<pkgbase>.git /tmp/aur-<pkgbase>
       cp packaging/aur/<pkgbase>/{PKGBUILD,.SRCINFO} packaging/aur/<pkgbase>/*.install /tmp/aur-<pkgbase>/ 2>/dev/null
       cd /tmp/aur-<pkgbase> && git add -A && git commit -m "Initial import" && git push

   Cloning a name nobody has used yet gives an empty repository; the first push creates the package.

## Updating later

-git packages need no update for new commits; AUR helpers rebuild from the newest commit. Run `refresh` and push
again only when a PKGBUILD changes (new dependency, new file, new pkgrel).

When a repository gets a release tag (`v0.1.0`), a release package can be added next to the -git one:
`source=("$pkgname-$pkgver.tar.gz::https://github.com/0xhashit/<repo>/archive/refs/tags/v$pkgver.tar.gz")`,
`updpkgsums` for the checksum, and the same build and package functions with `cd "<repo>-$pkgver"`.
