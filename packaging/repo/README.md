# Stillo's pacman repository (stillo.org/repo)

A signed pacman repository named `[stillo]`, served as plain files from stillo.org. Arch and Manjaro users add
it once, and `pacman -Syu` keeps every Stillo package up to date. Stillo Linux uses the same repository.
Live since 2026-12-13 at https://stillo.org/repo/ (key `8A1E EFB9 64AB D89C 445A F20D E93C 96C7 F03F 4B3A`); the website's
[packages page](https://stillo.org/packages.html) lists it from `repo/packages.json`.

## Public JSON list

https://stillo.org/repo/packages.json is the stable machine-readable package list (`application/json`,
`Access-Control-Allow-Origin: *`, `no-cache`), rewritten by `build-repo` on every publish. It carries
`"schema": 1`; fields are only added, and a change that removes or renames one raises the number. `index.py` documents
every field. It is for display and tools only: pacman trusts the signed `stillo.db`.

## Who can publish: only you

- **One signing key, kept on beast.** `make-key` creates it in its own GnuPG folder,
  `~/.local/share/stillo-repo/gnupg` (mode 700, protected by a passphrase you choose). It is separate from your
  everyday keyring and is never copied into a repository, CI system or server.
- **Every package and the database are signed with that key.** `build-repo` signs each package (`.sig`) and lets
  `repo-add --sign --verify` sign the database, refusing a package with a bad signature.
- **Users require both signatures.** `stillo-repo.conf` uses `SigLevel = Required`, so pacman refuses an
  unsigned or wrongly signed package and also refuses an unsigned or wrongly signed database. Users trust exactly
  this one key: `pacman-key --lsign-key`, or the `stillo-keyring` package, which works like `archlinux-keyring`.
- **The server only serves files.** nginx shows the folder read-only, and there is no upload form, API, CI token or
  shared account. Files arrive only through `publish`, which is rsync over SSH from beast with your own SSH key.
  Someone who broke into the server still could not get a package installed, because they don't have the signing key.

There is one limit. pacman trusts every key in a user's keyring for every repository, so a package signed with an
Arch developer's key would also pass. Such a package would still have to get onto stillo.org, which only you can
upload to.

### Backing up the key

Copy the folder `~/.local/share/stillo-repo/gnupg` to two offline places, for example an encrypted USB stick
and your password manager's file storage:

    tar -C ~/.local/share/stillo-repo -czf stillo-repo-key.tar.gz gnupg

It holds the secret key and, in `openpgp-revocs.d/`, a revocation certificate. If the key is ever stolen, publish
that certificate: put the fingerprint in `keyring/stillo-revoked`, make a new key and ship a new `stillo-keyring`.
The key expires after 3 years. Extend it before then with
`GNUPGHOME=~/.local/share/stillo-repo/gnupg gpg --quick-set-expire <fingerprint> 3y`, then re-export it with
`make-key`'s export lines.

## Files

| File | What it does |
|---|---|
| `make-key` | Run once. Creates the signing key and writes its public half to `keyring/` |
| `keyring/` | The `stillo-keyring` package: public key, `stillo-trusted`, `stillo-revoked` and an install script that runs `pacman-key --populate stillo` |
| `build-repo` | Picks the newest file of each Stillo package from `packaging/arch/out` (and the keyring), signs it, and builds `stillo.db` in `~/.cache/stillo-repo/www/repo/stillo/os/x86_64/`. It leaves out packages that another one replaces, such as `stillo-apps` |
| `publish` | rsync to the server. It only shows a dry run unless you pass `--yes`. Packages go first and the database last |
| `stillo-repo.conf` | The `pacman.conf` lines for users and for Stillo Linux |
| `hosting/nginx.conf` | A copy of stillo-website's nginx.conf with the `location ^~ /repo/` block |
| `index.py` | Writes `repo/packages.json` for the packages page (display only) |

## stillo-desktop: everything in one package

`stillo-desktop` installs the desktop and every app: Terminal, Files, System Monitor, Backups, Drivers,
Calendar sync and Agent. It depends on them by name only, without version pins, so each app updates on its own.
When a new app joins the list, the next `pacman -Syu` installs it. `stillo-desktop` took over from `stillo-apps`
and `replaces` it, so `pacman -Syu` swaps one for the other by itself. The login screen (`stillo-greeter`) is an
optional dependency, because it brings greetd. `stillo-updates` stays with Stillo Linux.

## Publishing a new build

    packaging/arch/build-package
    packaging/repo/build-repo          # asks for the key's passphrase
    packaging/repo/publish             # dry run
    packaging/repo/publish --yes

Hosting is set up: Coolify's stillo-website app has a directory mount from the server's `/data/stillo-repo` to
`/srv/stillo-repo`, and its nginx serves that at `/repo/`. `publish.conf` (not exported) holds the upload target.

## First publish, step by step (done 2026-12-13)

1. `packaging/repo/make-key "Stillo Package Signing <packages@stillo.org>"`, then back up the folder (see above).
2. `packaging/arch/build-package`. For packages that suit Arch as well as Manjaro, build in a clean Arch chroot
   (`sudo pacman -S devtools`, then `extra-x86_64-build` in `packaging/arch`), still on beast.
3. `packaging/repo/build-repo`
4. Hosting, once: in Coolify, give the stillo-website app a directory mount from the server's `/data/stillo-repo`
   to `/srv/stillo-repo`, add `hosting/nginx-repo.conf` to the website's `nginx.conf`, and deploy the website.
5. Write `packaging/repo/publish.conf` with `STILLO_REPO_DEST=<user>@<server>:/data/stillo-repo/` (this file is
   never exported). Then run `packaging/repo/publish` to see what would change, and `publish --yes` to upload.
6. Check from another machine: `curl -I https://stillo.org/repo/stillo/os/x86_64/stillo.db`.

## For users (goes on the website once it's live)

    curl -O https://stillo.org/repo/stillo.asc
    sudo pacman-key --add stillo.asc
    sudo pacman-key --lsign-key <fingerprint>        # compare it with the one on stillo.org
    printf '\n[stillo]\nSigLevel = Required\nServer = https://stillo.org/repo/$repo/os/$arch\n' | sudo tee -a /etc/pacman.conf
    sudo pacman -Syu stillo-keyring stillo-desktop

## Stillo Linux (the ISO)

The image is built from the local `[stillo]` repository in `iso/repo` as before. An installed system also needs the
online repository, so it keeps getting updates. The installer should append `stillo-repo.conf` to the
target's `/etc/pacman.conf`, and `stillo-keyring` should be on the image so that `pacman-key --populate` trusts the
key. These two changes are not made yet; they need a VM install test.

## Tested on beast (2026-12-13, with a throwaway key in a scratch folder)

Served over HTTP on localhost to a scratch pacman root:
- With the key not trusted, pacman refuses the database.
- With the key trusted, it lists 12 packages and installs `stillo-keyring` and `stillo-desktop`.
- With `stillo-apps` installed, `-Su` offers "Replace stillo-apps with stillo/stillo-desktop".
- It refuses a package that was changed after signing.
- It refuses a database signed by a different key.

The keyring package's install script could not run in the scratch root (no pacman-key in it). That is expected
there, and it has not been tested on a real system yet.
