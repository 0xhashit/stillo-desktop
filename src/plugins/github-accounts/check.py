#!/usr/bin/env python3
"""Check GitHub Accounts in a throwaway HOME with two fake gh accounts, on a private session bus.

Never touches the real ~/.gitconfig, ~/.ssh or gh credentials: HOME, XDG_CONFIG_HOME and the bus are all
private, and the plugin is started offline so it never calls the GitHub API. Needs gh, git and ssh; it is
skipped (exit 77) when one of them is missing."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

from gi.repository import GLib

PLUGIN = os.path.abspath(sys.argv[1])
if not all(shutil.which(tool) for tool in ("gh", "git", "ssh", "gdbus", "dbus-daemon")):
    print("skipping: gh, git, ssh, gdbus and dbus-run-session are needed")
    sys.exit(77)
home = tempfile.mkdtemp(prefix="stillo-accounts-")
runtime = os.path.join(home, "runtime")
os.makedirs(runtime, mode=0o700)
# A bus without service activation: no keyring or gvfs can start, so gh keeps the fake tokens in hosts.yml
# and nothing reaches the real user's keyring.
bus_config = os.path.join(home, "bus.conf")
with open(bus_config, "w") as f:
    f.write(f"""<busconfig><type>session</type><listen>unix:dir={runtime}</listen><auth>EXTERNAL</auth>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/>
<allow own="*"/></policy></busconfig>""")
daemon = subprocess.Popen(["dbus-daemon", "--config-file", bus_config, "--nofork", "--print-address=1"],
                          stdout=subprocess.PIPE, text=True)
os.environ["DBUS_SESSION_BUS_ADDRESS"] = daemon.stdout.readline().strip()
config = os.path.join(home, ".config")
env = {"PATH": os.environ["PATH"], "HOME": home, "XDG_CONFIG_HOME": config, "LANG": "C.UTF-8",
       "DBUS_SESSION_BUS_ADDRESS": os.environ["DBUS_SESSION_BUS_ADDRESS"], "GH_NO_UPDATE_NOTIFIER": "1",
       "STILLO_GITHUB_ACCOUNTS_OFFLINE": "1", "XDG_RUNTIME_DIR": runtime, "STILLO_PLUGIN_ID": "org.stillo.GitHubAccounts",
       "PYTHONPATH": os.path.join(os.path.dirname(PLUGIN), "..", "sdk"), "XDG_CACHE_HOME": os.path.join(home, ".cache")}
os.makedirs(os.path.join(config, "gh"))
os.makedirs(os.path.join(home, ".ssh"), mode=0o700)
with open(os.path.join(config, "gh", "hosts.yml"), "w") as f:
    f.write("github.com:\n    git_protocol: https\n    users:\n        octo-work:\n            oauth_token: gho_fakework\n"
            "        octo-home:\n            oauth_token: gho_fakehome\n    user: octo-home\n    oauth_token: gho_fakehome\n")
with open(os.path.join(home, ".gitconfig"), "w") as f:
    f.write("[user]\n\tname = Original Name\n\temail = original@example.org\n\tsigningkey = ABCDEF0123456789\n"
            "[core]\n\teditor = vi\n")
SSH_ORIGINAL = "Host build\n\tHostName build.example.org\n\tUser me\n"
with open(os.path.join(home, ".ssh", "config"), "w") as f:
    f.write(SSH_ORIGINAL)
for key in ("id_work", "id_home"):
    for suffix in ("", ".pub"):
        with open(os.path.join(home, ".ssh", key + suffix), "w") as f:
            f.write("fake\n")
# The desktop widget: shown on the desktop (so it fetches), from a fixture instead of the GitHub API.
schemas = os.path.join(home, "schemas")
os.makedirs(schemas)
shutil.copy(os.path.join(os.path.dirname(PLUGIN), "..", "..", "..", "data", "defaults", "org.stillo.desktop.gschema.xml"),
            schemas)
subprocess.run(["glib-compile-schemas", schemas], check=True)
os.makedirs(os.path.join(config, "glib-2.0", "settings"))
with open(os.path.join(config, "glib-2.0", "settings", "keyfile"), "w") as f:
    f.write("[org/stillo/desktop/widgets]\nplacement={'org.stillo.GitHubAccounts': 'both'}\n")
fixture = os.path.join(home, "overview.json")


def pr(number, title, repo, state=None, draft=False):
    commits = {"nodes": [{"commit": {"statusCheckRollup": {"state": state} if state else None}}]}
    return {"title": title, "url": f"https://github.com/{repo}/pull/{number}", "number": number, "isDraft": draft,
            "repository": {"nameWithOwner": repo}, "commits": commits}


with open(fixture, "w") as f:
    json.dump({"graphql": {"data": {
        "reviews": {"issueCount": 2, "nodes": [pr(7, "Add dark mode", "acme/app"), {}, pr(9, "Bump deps", "acme/lib")]},
        "mine": {"issueCount": 3, "nodes": [pr(1, "Fix login", "octo/site", "SUCCESS"),
                                            pr(2, "Faster build", "octo/site", "FAILURE"),
                                            pr(3, "WIP: new docs", "octo/docs", None, True)]},
        "issues": {"issueCount": 1, "nodes": [{"title": "Crash on start", "url": "https://github.com/acme/app/issues/4",
                                               "number": 4, "repository": {"nameWithOwner": "acme/app"}}]},
        # What the notifications compare between two checks (on by default: assigned, review requests to
        # you, comments on assigned pull requests, reviews and checks of yours, mentions).
        "ev_direct": {"nodes": [pr(7, "Add dark mode", "acme/app")]},
        "ev_assigned": {"nodes": []},
        "ev_mine": {"nodes": [pr(1, "Fix login", "octo/site", "SUCCESS")]}}},
        "notifications": [{"id": str(n)} for n in range(5)]}, f)
# The extension helper runs without pkexec into a private policy root; a "deny" file makes it fail like a
# cancelled password prompt.
EXTENSION_ID = "lpbnpdipfdakcnogafbalgjhklhkdgpf"
policy_root, deny = os.path.join(home, "etc"), os.path.join(home, "deny")
helper = os.path.join(home, "extension-helper")
with open(os.path.join(os.path.dirname(PLUGIN), "stillo-github-browser-extension.in")) as f:
    script = f.read().replace("@ID@", EXTENSION_ID).replace("@DATADIR@", "/usr/share/stillo/browser/github-accounts")
with open(helper, "w") as f:
    f.write(script.replace("set -eu\n", f"set -eu\ntest -e {deny} && exit 126\n", 1))
env.update(STILLO_GITHUB_ACCOUNTS_EXTENSION_HELPER="sh " + helper, STILLO_POLICY_ROOT=policy_root)
env.update(STILLO_PLUGIN_MANIFEST=os.path.join(os.path.dirname(PLUGIN), "org.stillo.GitHubAccounts.plugin"),
           STILLO_PLUGIN_SETTINGS=os.path.join(config, "stillo", "plugins", "org.stillo.GitHubAccounts.ini"))
env.update(GSETTINGS_SCHEMA_DIR=schemas, GSETTINGS_BACKEND="keyfile", STILLO_GITHUB_ACCOUNTS_OVERVIEW=fixture)
GITCONFIG_ORIGINAL = open(os.path.join(home, ".gitconfig")).read()
failures = []


def run(*argv):
    return subprocess.run(argv, env=env, capture_output=True, text=True, cwd=home).stdout.strip()


def call(method, *args):
    result = subprocess.run(["gdbus", "call", "--session", "-d", "org.stillo.GitHubAccounts", "-o",
                             "/org/stillo/GitHubAccounts", "-m", f"org.stillo.GitHubAccounts1.{method}", *args],
                            env=env, capture_output=True, text=True)
    return result.stdout.strip() or result.stderr.strip()


def plugin_bus():
    from gi.repository import Gio
    return Gio.DBusConnection.new_for_address_sync(
        env["DBUS_SESSION_BUS_ADDRESS"], Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
        | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)


def dbus(path, interface, method, args=None, reply=None):
    from gi.repository import Gio
    return plugin_bus().call_sync("org.stillo.GitHubAccounts", path, interface, method, args,
                                  None if reply is None else GLib.VariantType(reply), Gio.DBusCallFlags.NONE,
                                  3000, None).unpack()


def menu():
    """The top-bar menu as (id, label, checked, has its own coloured mark) rows."""
    layout = dbus("/MenuBar", "com.canonical.dbusmenu", "GetLayout", GLib.Variant("(iias)", (0, -1, [])))[1]
    rows = []
    for child in layout[2]:
        number, props, _ = child
        rows.append((number, props.get("label", ""), props.get("toggle-state") == 1, "icon-data" in props))
    return rows


def click(label):
    number = next(n for n, text, _, _ in menu() if text == label)
    dbus("/MenuBar", "com.canonical.dbusmenu", "Event", GLib.Variant("(isvu)", (number, "clicked",
                                                                                   GLib.Variant("s", ""), 0)))


def icon():
    return dbus("/StatusNotifierItem", "org.freedesktop.DBus.Properties", "Get",
                GLib.Variant("(ss)", ("org.kde.StatusNotifierItem", "IconName")))[0]


def expect(what, check, timeout=5.0):
    deadline = time.time() + timeout
    while True:
        value = check()
        if value is True:
            print(f"ok - {what}")
            return
        if time.time() > deadline:
            failures.append(what)
            print(f"FAIL - {what}: {value!r}")
            return
        time.sleep(0.1)


def git_file(key):  # what ~/.gitconfig itself says, without includes
    return run("git", "config", "--no-includes", "--file", os.path.join(home, ".gitconfig"), "--get", key)


def git(key):  # what git commands see: the global config with its includes
    return run("git", "config", "--includes", "--global", "--get", key)


def https_token():
    result = subprocess.run(["git", "credential", "fill"], input="protocol=https\nhost=github.com\n\n", env=dict(env, GIT_TERMINAL_PROMPT="0"),
                            capture_output=True, text=True, cwd=home)
    return next((line[9:] for line in result.stdout.splitlines() if line.startswith("password=")), result.stderr.strip())


def ssh_identity():
    lines = run("ssh", "-G", "-F", os.path.join(home, ".ssh", "config"), "github.com").splitlines()
    return [line.split(" ", 1)[1] for line in lines if line.startswith("identityfile ")]


def widget():
    """The overview widget's content, from the desktop widgets interface."""
    found = dict(dbus("/org/stillo/DesktopWidgets", "org.stillo.DesktopWidgets1", "GetWidgets", None, "(a(sa{sv}))")[0])
    return found.get("overview", {})


def gh_active():
    return [line.split(":", 1)[1].strip() for line in open(os.path.join(config, "gh", "hosts.yml"))
            if line.startswith("    user:")][0]


def crx_is_current():
    """The packed CRX (installed by policy) must hold exactly the extension's current files: run pack-crx."""
    import io
    import struct
    import zipfile
    folder = os.path.join(os.path.dirname(PLUGIN), "browser")
    data = open(os.path.join(folder, "github-accounts.crx"), "rb").read()
    if data[:4] != b"Cr24":
        return "not a CRX"
    packed = zipfile.ZipFile(io.BytesIO(data[12 + struct.unpack("<I", data[8:12])[0]:]))
    stale = [n for n in packed.namelist() if packed.read(n) != open(os.path.join(folder, n), "rb").read()]
    return not stale or f"stale in the CRX: {stale}; run browser/pack-crx"


expect("the packed CRX matches the extension's files", crx_is_current, timeout=0)
# A notification server on the private bus that writes down what it is asked to show.
shown_log = os.path.join(home, "notifications.jsonl")
notifications = subprocess.Popen([sys.executable, "-c", """
import json, sys
from gi.repository import Gio, GLib
XML = '<node><interface name="org.freedesktop.Notifications"><method name="Notify"><arg type="s"/><arg type="u"/>' \\
      '<arg type="s"/><arg type="s"/><arg type="s"/><arg type="as"/><arg type="a{sv}"/><arg type="i"/>' \\
      '<arg type="u" direction="out"/></method></interface></node>'
count = [0]
def call(connection, sender, path, interface, method, params, invocation):
    count[0] += 1
    with open(sys.argv[1], "a") as log:
        log.write(json.dumps(params.unpack()[:6]) + "\\n")
    invocation.return_value(GLib.Variant("(u)", (count[0],)))
def acquired(connection, name):
    connection.register_object("/org/freedesktop/Notifications", Gio.DBusNodeInfo.new_for_xml(XML).interfaces[0],
                               call, None, None)
Gio.bus_own_name(Gio.BusType.SESSION, "org.freedesktop.Notifications", 0, acquired, None, None)
GLib.MainLoop().run()
""", shown_log], env=env)


def activity():
    """The GitHub activity notifications shown so far: (summary, body) of those with an Open action."""
    try:
        with open(shown_log) as log:
            return [(n[3], n[4]) for n in map(json.loads, log) if n[5] == ["default", "Open"]]
    except OSError:
        return []


plugin = subprocess.Popen([PLUGIN], env=env)
try:
    expect("the plugin owns its bus name", lambda: "octo-work" in call("GetAccounts") or call("GetAccounts"))
    work_key, home_key = os.path.join(home, ".ssh", "id_work"), os.path.join(home, ".ssh", "id_home")
    call("Update", "octo-work", "Work Person", "work@example.com", work_key)
    call("Update", "octo-home", "Home Person", "home@example.net", home_key)
    print(call("SetSigningKey", "octo-work", work_key + ".pub"))
    expect("a missing signing key file is refused",
           lambda: "does not exist" in call("SetSigningKey", "octo-work", "/nope/key.pub") or "accepted")
    expect("the active gh account's email is git's", lambda: git("user.email") == "home@example.net" or git("user.email"))
    expect("HTTPS uses gh as the github.com credential helper",
           lambda: "auth git-credential" in run("git", "config", "--includes", "--global", "--get-all",
                                                "credential.https://github.com.helper") or "missing")
    expect("SSH to github.com uses the home key", lambda: ssh_identity()[:1] == [home_key] or ssh_identity())
    print(call("Switch", "octo-work"))
    expect("gh switched to octo-work", lambda: gh_active() == "octo-work" or gh_active())
    expect("git name follows the switch", lambda: git("user.name") == "Work Person" or git("user.name"))
    expect("~/.gitconfig itself shows the new email", lambda: git_file("user.email") == "work@example.com" or git_file("user.email"))
    expect("~/.gitconfig itself shows the new name", lambda: git_file("user.name") == "Work Person" or git_file("user.name"))
    expect("~/.gitconfig signs with the work account's SSH key",
           lambda: (git_file("user.signingkey"), git_file("gpg.format")) == (work_key + ".pub", "ssh")
           or (git_file("user.signingkey"), git_file("gpg.format")))
    expect("git email follows the switch", lambda: git("user.email") == "work@example.com" or git("user.email"))
    expect("git's HTTPS credential for github.com is the new account's token", lambda: https_token() == "gho_fakework" or https_token())
    expect("SSH follows the switch", lambda: ssh_identity()[:1] == [work_key] or ssh_identity())
    expect("other SSH hosts are untouched",
           lambda: "build.example.org" in run("ssh", "-G", "-F", os.path.join(home, ".ssh", "config"), "build") or "lost")
    run("gh", "auth", "switch", "--hostname", "github.com", "--user", "octo-home")
    expect("an account without its own signing key gets the original one back",
           lambda: (git_file("user.signingkey"), git_file("gpg.format")) == ("ABCDEF0123456789", "")
           or (git_file("user.signingkey"), git_file("gpg.format")))
    expect("a switch made with gh in a terminal is followed", lambda: git("user.email") == "home@example.net" or git("user.email"))
    expect("the menu state reports the active account", lambda: "('octo-home', 'Home Person', 'home@example.net'" in call("GetAccounts") and "true" in call("GetAccounts") or call("GetAccounts"))
    expect("the top-bar menu lists both accounts and marks the active one",
           lambda: [(t, c) for _, t, c, _ in menu()][:2] == [("octo-work", False), ("octo-home", True)] or menu())
    expect("each account row carries its coloured GitHub mark", lambda: all(m for _, _, _, m in menu()[:2]) or menu())
    expect("the menu ends with Add and Manage",
           lambda: [t for _, t, _, _ in menu()][-2:] == ["Add GitHub Account…", "Manage Accounts…"] or menu())
    default = icon()
    expect("the top-bar icon is the mark in the active account's colour",
           lambda: default.endswith(".svg") and "fill=" in open(default).read() or default)
    print(call("SetColor", "octo-home", "#ff375f"))
    expect("choosing a colour in Settings retints the icon",
           lambda: icon().endswith("github-mark-ff375f.svg") and 'fill="#FF375F"' in open(icon()).read() or icon())
    expect("the colour is remembered", lambda: "'octo-home': '#FF375F'" in call("GetColors") or call("GetColors"))
    expect("a bad colour is refused", lambda: "not a colour" in call("SetColor", "octo-home", "red") or "accepted")
    click("octo-work")
    expect("picking an account in the menu switches", lambda: git("user.email") == "work@example.com" or git("user.email"))
    expect("the icon follows the switch to the other account's colour",
           lambda: icon() != os.path.join(home, ".cache/stillo/github-accounts/github-mark-ff375f.svg") or icon())
    expect("the menu marks the new active account",
           lambda: [(t, c) for _, t, c, _ in menu()][:2] == [("octo-work", True), ("octo-home", False)] or menu())
    click("octo-home")
    expect("and back", lambda: git("user.email") == "home@example.net" or git("user.email"))
    expect("a switch to an unknown account is refused", lambda: "not signed in" in call("Switch", "nobody") or "accepted")
    host = subprocess.Popen([os.path.join(os.path.dirname(PLUGIN), "stillo-github-browser-host")], env=env,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def host_message(wait=5):
        import select
        import struct
        if not select.select([host.stdout], [], [], wait)[0]:
            return None
        length = struct.unpack("=I", host.stdout.read(4))[0]
        return json.loads(host.stdout.read(length))

    def policies():
        found = []
        for d in ("chromium/policies/managed", "opt/chrome/policies/managed", "brave/policies/managed",
                  "opt/edge/policies/managed"):
            path = os.path.join(policy_root, d, "stillo-github-accounts.json")
            if os.path.exists(path):
                found.append(json.load(open(path)))
        return found

    expect("Switch github.com too is off until the user turns it on", lambda: "false" in call("GetBrowserSwitch") or call("GetBrowserSwitch"))
    expect("while it is off, the browser hears nothing", lambda: host_message(2) is None or "sent")
    expect("and no browser policy is written", lambda: policies() == [] or policies())
    call("SetBrowserSwitch", "true")
    expect("turning it on force-installs the extension in Chromium, Chrome, Brave and Edge",
           lambda: len(policies()) == 4 and all(p["ExtensionSettings"][EXTENSION_ID]["installation_mode"] == "force_installed"
                                               for p in policies()) or policies())
    expect("from the packaged CRX's update manifest",
           lambda: policies()[0]["ExtensionSettings"][EXTENSION_ID]["update_url"].endswith("/github-accounts-updates.xml") or policies())
    expect("turning it on is saved with the plugin's settings",
           lambda: "browser-switch=true" in open(env["STILLO_PLUGIN_SETTINGS"]).read() or "not saved")
    expect("the browser host then tells the extension the active account", lambda: host_message() == {"active": "octo-home"} or "other")
    click("octo-work")
    expect("and tells it again after a switch", lambda: host_message() == {"active": "octo-work"} or "other")
    call("SetBrowserSwitch", "false")
    expect("turning it off removes the extension's policy again", lambda: policies() == [] or policies())
    click("octo-home")
    expect("while it is off, a switch is not sent to the browser", lambda: host_message(2) is None or "sent")
    open(deny, "w").close()
    call("SetBrowserSwitch", "true")
    expect("a cancelled password prompt turns the switch back off", lambda: "false" in call("GetBrowserSwitch") or call("GetBrowserSwitch"))
    expect("and nothing is installed", lambda: policies() == [] or policies())
    os.remove(deny)
    call("SetBrowserSwitch", "true")
    expect("turning it on sends the account switched to meanwhile", lambda: host_message() == {"active": "octo-home"} or "other")
    click("octo-work")
    host_message()
    host.stdin.close()
    expect("the host exits when the browser disconnects", lambda: host.wait(5) == 0 or host.returncode)
    call("SetBrowserSwitch", "false")
    click("octo-home")
    expect("the widget shows the review requests as its headline",
           lambda: (widget().get("headline"), widget().get("caption")) == ("2", "Review requests") or widget())
    expect("the widget counts pull requests, issues and unread notifications",
           lambda: [r[1:] for r in widget().get("rows", [])][:3] == [("Pull requests", "3"), ("Issues", "1"), ("Unread", "5")]
           or widget().get("rows"))
    expect("each count opens its GitHub page",
           lambda: widget().get("row-ids") == ["row-pulls", "row-issues", "row-unread", "row-checks"] or widget())
    expect("the widget reports failing checks", lambda: widget().get("rows", [None] * 4)[3][1:] == ("Checks", "1 failing")
           or widget().get("rows"))
    expect("the widget lists review requests, your pull requests and issues in sections",
           lambda: [(t, b) for t, b, _ in widget().get("sections", [])]
           == [("Review requests", "2"), ("Your pull requests", "3"), ("Assigned issues", "1")] or widget().get("sections"))
    expect("a failing pull request comes first and says why",
           lambda: widget()["sections"][1][2][0][1:] == ("Faster build", "Checks failing · site #2")
           and widget()["sections"][1][2][2][2].startswith("Draft") or widget().get("sections"))
    expect("the widget names the active account", lambda: widget().get("footnote") == "octo-home" or widget())
    expect("the widget is tinted like the account", lambda: widget().get("tint") == "pink" or widget().get("tint"))
    expect("the widget offers large, wide and extra large", lambda: widget().get("sizes") == ["large", "wide", "extra-large"] or widget())
    click("octo-work")
    expect("the widget follows an account switch", lambda: widget().get("footnote") == "octo-work" or widget())
    click("octo-home")
    expect("the first checks only remember what is on GitHub", lambda: activity() == [] or activity())
    with open(fixture) as f:
        changed = json.load(f)
    found = changed["graphql"]["data"]
    found["ev_direct"]["nodes"].append(pr(11, "Speed up search", "acme/lib"))
    found["ev_assigned"]["nodes"].append({"title": "Crash on start", "url": "https://github.com/acme/app/issues/4",
                                          "number": 4, "repository": {"nameWithOwner": "acme/app"},
                                          "comments": {"totalCount": 0, "nodes": []}})
    found["ev_mine"]["nodes"][0]["commits"]["nodes"][0]["commit"]["statusCheckRollup"]["state"] = "FAILURE"
    with open(fixture, "w") as f:
        json.dump(changed, f)
    settings_file = os.path.join(config, "stillo", "plugins", "org.stillo.GitHubAccounts.ini")
    with open(settings_file, "a") as f:  # a changed notification setting checks again at once
        f.write("notify-merged=true\n")
    expect("what changed since the last check is notified, about you only",
           lambda: activity() == [("Review requested", "Speed up search\nacme/lib #11"),
                                  ("Issue assigned to you", "Crash on start\nacme/app #4"),
                                  ("Checks failed", "Fix login\nocto/site #1")] or activity())
    found["ev_direct"]["nodes"].append(pr(12, "Another", "acme/lib"))
    with open(fixture, "w") as f:
        json.dump(changed, f)
    with open(settings_file, "a") as f:
        f.write("notify-merged=false\nnotify-assigned=false\nnotify-review-requested=false\nnotify-comments-assigned=false\n"
                "notify-reviews=false\nnotify-checks=false\nnotify-mentions=false\n")
    time.sleep(1.5)
    expect("with every notification turned off in Settings nothing more is shown", lambda: len(activity()) == 3 or activity())
    print(call("SetManaged", "false"))
    expect("turning management off restores ~/.gitconfig",
           lambda: open(os.path.join(home, ".gitconfig")).read() == GITCONFIG_ORIGINAL or open(os.path.join(home, ".gitconfig")).read())
    expect("turning management off restores ~/.ssh/config",
           lambda: open(os.path.join(home, ".ssh", "config")).read() == SSH_ORIGINAL or open(os.path.join(home, ".ssh", "config")).read())
    expect("the user's own identity is back", lambda: git("user.email") == "original@example.org" or git("user.email"))
    print(call("SetManaged", "true"))
    expect("turning it on again reapplies", lambda: git("user.email") == "home@example.net" or git("user.email"))
    print(call("Remove", "octo-work"))
    expect("signing out removes the account", lambda: "octo-work" not in call("GetAccounts") or call("GetAccounts"))
finally:
    plugin.terminate()
    plugin.wait(5)
    notifications.terminate()
    daemon.terminate()
    shutil.rmtree(home, ignore_errors=True)
sys.exit(1 if failures else 0)
