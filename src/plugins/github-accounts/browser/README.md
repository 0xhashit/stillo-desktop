# Stillo GitHub Accounts for the browser

When you switch GitHub accounts in the Stillo top bar, this extension switches github.com in your browser to
the same account. It uses GitHub's own account switcher (avatar menu → ⇄ Switch account) in a github.com tab,
just as you would, so it only switches between accounts you have added on github.com. It never reads or
writes cookies, saved passwords or any other browser data.

The Stillo package installs the extension here and a small helper (a native messaging host) that tells it
which account is active. The extension does nothing while the GitHub Accounts plugin is off.

## Add it

**Chromium, Chrome, Brave and Edge:** turn on **Switch github.com too** in Settings → Accounts (or Settings →
Plugins → GitHub Accounts) and enter your password. Stillo then adds the extension through a browser policy
file of its own (`/etc/<browser>/policies/managed/stillo-github-accounts.json`), from the packed
`github-accounts.crx` here; the browser shows it as installed by your administrator. Turning the switch off
removes the policy file and the browser removes the extension. Your browser profiles are never edited.

**Firefox:** release Firefox only installs extensions signed by Mozilla, and this one is not signed yet. Until it
is, `about:debugging` → **This Firefox** → **Load Temporary Add-on** (pick `manifest.json`) loads it until the
browser restarts; Firefox Developer Edition, Nightly and ESR can install it unsigned once
`xpinstall.signatures.required` is false in `about:config`. Allow it on github.com when Firefox asks.

## How it behaves

- After a switch on the desktop, the github.com tab you are looking at switches; with no github.com tab open,
  the next github.com page you open does. Other open github.com tabs show the new account when reloaded.
- A switch on github.com itself is left alone; only desktop switches are followed.
- If the account was never added on github.com, a notification says to add it there once.
