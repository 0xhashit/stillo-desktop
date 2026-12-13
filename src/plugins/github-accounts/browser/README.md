# Stillo GitHub Accounts for the browser

When you switch GitHub accounts in the Stillo top bar, this extension switches github.com in your browser to
the same account. It uses GitHub's own account switcher (avatar menu → ⇄ Switch account) in a github.com tab,
just as you would, so it only switches between accounts you have added on github.com. It never reads or
writes cookies, saved passwords or any other browser data.

The Stillo package installs the extension here and a small helper (a native messaging host) that tells it
which account is active. The extension does nothing while the GitHub Accounts plugin is off.

## Add it once

**Chromium or Chrome:** open `chrome://extensions`, turn on **Developer mode**, click **Load unpacked** and
choose `/usr/share/stillo/browser/github-accounts`.

**Firefox:** release Firefox only installs signed extensions. Firefox Developer Edition, Nightly and ESR can
install it unsigned once `xpinstall.signatures.required` is false in `about:config`: zip the folder's files
and choose **Install Add-on From File** in `about:addons`. In any Firefox, `about:debugging` → **This Firefox**
→ **Load Temporary Add-on** (pick `manifest.json`) loads it until the browser restarts. Firefox asks before
an extension may run on a site: allow it on github.com (extensions menu, or the add-on's **Permissions** tab).

## How it behaves

- After a switch on the desktop, the github.com tab you are looking at switches; with no github.com tab open,
  the next github.com page you open does. Other open github.com tabs show the new account when reloaded.
- A switch on github.com itself is left alone; only desktop switches are followed.
- If the account was never added on github.com, a notification says to add it there once.
