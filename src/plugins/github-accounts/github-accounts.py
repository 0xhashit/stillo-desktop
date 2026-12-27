#!/usr/bin/env python3
"""GitHub Accounts: pick the active GitHub account from the Stillo top bar.

Switching an account changes, for the logged-in user:
- the active `gh` account (`gh auth switch`), which is also what HTTPS git uses, because the managed
  include below makes `gh auth git-credential` the credential helper for github.com;
- git's user.name, user.email and signing key (user.signingkey, with gpg.format ssh or openpgp), written to
  ~/.gitconfig itself with `git config --global`; what was there before the first switch is kept and put back
  when management is turned off, and an account without its own signing key gets the original one;
- the SSH key used for github.com, through an ssh_config include that this plugin owns and rewrites.

Besides the identity above, the user's own files get one line each, added once: `include.path` (for the
HTTPS credential helper) in the global git config (added with
`git config --global --add`, so git writes it) and `Include` at the top of ~/.ssh/config, the latter only
once an account has an SSH key. Turning "Manage Git and SSH" off in Settings removes both lines again.

Accounts come from gh itself, so tokens stay in gh's keyring or config. "Add GitHub Account" in Settings runs
`gh auth login --web` here without a terminal: Settings shows its one-time code and opens the browser, and
the new account's name and noreply email are then filled in from the GitHub API.
Names, emails and SSH keys live in ~/.config/stillo/github-accounts.ini and are edited in
Settings → Accounts, which talks to this plugin over org.stillo.GitHubAccounts1.
In the top bar it is a GitHub mark tinted with the active account's colour (chosen per account in
Settings → Accounts). Clicking it opens a small menu: every account with the active one marked, then
"Add GitHub Account…" and "Manage Accounts…". Picking an account switches to it.
On the desktop (Settings → Widgets → Show in: Desktop or Both) it is a widget for the active account: review
requests as the headline, counts of pull requests, issues, unread notifications and failing checks, and
sections listing review requests, your pull requests (failing checks first) and assigned issues; a click
opens one on GitHub. It asks gh every few minutes, and only while the widget is on the desktop or a GitHub
notification is on. Settings → Accounts (and Settings → Plugins) choose whether review requests to your teams
count, which repositories the widget and the notifications cover, and which changes notify you: assigned to
you, reviews requested from you, comments, reviews and failed checks on your pull requests, merges and
mentions. The first check after a start or an account switch only remembers what is there.
Uses Python 3, PyGObject (Gio, GLib, and GdkPixbuf for the menu's coloured marks) and the stillo helper
module the desktop puts on PYTHONPATH."""
import configparser
import fnmatch
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import tempfile
import time

import gi
from gi.repository import Gio, GLib  # noqa: E402

import stillo  # noqa: E402  (on PYTHONPATH for every plugin the desktop starts)

try:
    gi.require_version("GdkPixbuf", "2.0")
    from gi.repository import GdkPixbuf  # noqa: E402
except (ValueError, ImportError):  # menu rows then go without their coloured mark
    GdkPixbuf = None

PLUGIN_ID = os.environ.get("STILLO_PLUGIN_ID", "org.stillo.GitHubAccounts")
HOST = "github.com"
HOME = os.path.expanduser("~")
CONFIG = os.environ.get("XDG_CONFIG_HOME") or os.path.join(HOME, ".config")
STATE = os.path.join(CONFIG, "stillo", "github-accounts.ini")
GIT_INCLUDE = os.path.join(CONFIG, "stillo", "git", "github-account.gitconfig")
SSH_INCLUDE = os.path.join(CONFIG, "stillo", "ssh", "github.conf")
SSH_CONFIG = os.path.join(HOME, ".ssh", "config")
GH_DIR = os.environ.get("GH_CONFIG_DIR") or os.path.join(CONFIG, "gh")
GH_HOSTS = os.path.join(GH_DIR, "hosts.yml")
OFFLINE = os.environ.get("STILLO_GITHUB_ACCOUNTS_OFFLINE") == "1"
CACHE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.join(HOME, ".cache"), "stillo", "github-accounts")
# The colours offered in Settings → Accounts, in order; a new account takes the next one not yet in use.
# The desktop widget: an overview of the active account, fetched with gh every few minutes (Settings → Check
# every), and only while the widget is on the desktop or a GitHub notification is turned on. STILLO_GITHUB_ACCOUNTS_OVERVIEW names a JSON file to show instead
# ({"graphql": <gh api graphql output>, "notifications": [...]}), for tests and labs.
OVERVIEW_FIXTURE = os.environ.get("STILLO_GITHUB_ACCOUNTS_OVERVIEW")
OVERVIEW_FRESH = 60   # a refresh sooner than this (an account change aside) reuses what is shown
# What each search asks for. The widget needs a little about each pull request; notifications also compare
# reviews and comments between two checks.
PR_FIELDS = ("... on PullRequest { title url number isDraft repository { nameWithOwner } "
             "commits(last: 1) { nodes { commit { statusCheckRollup { state } } } } }")
ISSUE_FIELDS = "... on Issue { title url number repository { nameWithOwner } }"
COMMENTS = "comments(last: 1) { totalCount nodes { url bodyText author { login } } }"
EVENT_FIELDS = ("... on PullRequest { title url number repository { nameWithOwner } "
                "commits(last: 1) { nodes { commit { statusCheckRollup { state } } } } "
                "latestReviews(last: 20) { nodes { id state url author { login } } } %s } "
                "... on Issue { title url number repository { nameWithOwner } %s }") % (COMMENTS, COMMENTS)
BRIEF_FIELDS = "... on PullRequest { title url number repository { nameWithOwner } }"
FIELDS = {"pr": PR_FIELDS, "issue": ISSUE_FIELDS, "event": EVENT_FIELDS, "brief": BRIEF_FIELDS}
FAILING = ("FAILURE", "ERROR")
NOTIFY_AT_ONCE = 4  # more events from one check than this become one summary notification
TINTS = {"blue": "#0A84FF", "indigo": "#5E5CE6", "purple": "#BF5AF2", "pink": "#FF375F", "red": "#FF453A",
         "orange": "#FF9F0A", "yellow": "#FFD60A", "green": "#30D158", "teal": "#40C8E0", "graphite": "#8E8E93"}
ICON = "stillo-github-symbolic"
# The browser extension is installed through machine policy in Chromium-based browsers; a pkexec helper
# writes or removes one policy file per browser. Labs and tests replace the helper and the policy root.
EXTENSION_HELPER = os.environ.get("STILLO_GITHUB_ACCOUNTS_EXTENSION_HELPER",
                                  "pkexec /usr/lib/stillo/stillo-github-browser-extension")
POLICY_ROOT = os.environ.get("STILLO_POLICY_ROOT", "/etc")
POLICY_DIRS = ("chromium/policies/managed", "opt/chrome/policies/managed", "brave/policies/managed",
               "opt/edge/policies/managed")
POLICY_NAME = "stillo-github-accounts.json"  # icons/ in the source, installed to the hicolor theme

COLORS = ["#0A84FF", "#FF9F0A", "#30D158", "#BF5AF2", "#FF375F", "#40C8E0", "#FFD60A", "#FF453A", "#8E8E93"]
COLOR_RE = re.compile(r"^#[0-9A-Fa-f]{6}$")
# The GitHub mark (Octicons "mark-github", MIT licence), tinted per account.
MARK_PATH = ("M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 0-.19-.01-.82-.01-1.49"
             "-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 "
             "1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59"
             ".82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 2.2.82.64-.18 1.32-.27 2-.27.68 0 1.36.09 2 .27 "
             "1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 0 3.07-1.87 3.75-3.65 "
             "3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.013 8.013 0 0016 8c0-4.42"
             "-3.58-8-8-8z")
MARK = "# Added by Stillo GitHub Accounts; turn off in Settings → Accounts to remove."

NODE = """<node>
  <interface name="org.stillo.GitHubAccounts1">
    <method name="GetAccounts"><arg type="a(ssssb)" direction="out"/></method>
    <method name="GetManaged"><arg type="b" direction="out"/></method>
    <method name="SetManaged"><arg type="b" direction="in"/></method>
    <method name="Switch"><arg type="s" direction="in"/></method>
    <method name="Update"><arg type="s" direction="in"/><arg type="s" direction="in"/>
      <arg type="s" direction="in"/><arg type="s" direction="in"/></method>
    <method name="Add"/>
    <method name="CancelLogin"/>
    <method name="GetLogin"><arg type="b" direction="out"/><arg type="s" direction="out"/>
      <arg type="s" direction="out"/></method>
    <signal name="LoginChanged"><arg type="b"/><arg type="s"/><arg type="s"/></signal>
    <signal name="LoginFinished"><arg type="b"/><arg type="s"/></signal>
    <method name="Remove"><arg type="s" direction="in"/></method>
    <method name="SshKeys"><arg type="as" direction="out"/></method>
    <method name="SigningKeys"><arg type="a(ss)" direction="out"/></method>
    <method name="GetSigningKeys"><arg type="a{ss}" direction="out"/></method>
    <method name="SetSigningKey"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
    <method name="GetColors"><arg type="a{ss}" direction="out"/></method>
    <method name="SetColor"><arg type="s" direction="in"/><arg type="s" direction="in"/></method>
    <signal name="Changed"/>
      <method name="GetBrowserSwitch"><arg type="b" direction="out"/></method>
    <method name="SetBrowserSwitch"><arg type="b" direction="in"/></method>
  </interface>
</node>"""


def read_yaml_maps(text):
    """The subset of YAML gh writes to hosts.yml: nested maps of scalars, and `{}` for an empty map."""
    root = {}
    stack = [(-1, root)]
    for raw in text.splitlines():
        line = raw.split(" #", 1)[0].rstrip()
        if not line.strip() or line.lstrip().startswith(("#", "-")):
            continue
        indent = len(line) - len(line.lstrip(" "))
        key, _, value = line.strip().partition(":")
        key, value = key.strip().strip("\"'"), value.strip()
        while stack[-1][0] >= indent:
            stack.pop()
        parent = stack[-1][1]
        if value in ("", "{}"):
            parent[key] = {}
            if not value:
                stack.append((indent, parent[key]))
        else:
            parent[key] = value.strip("\"'")
    return root


def gitconfig_value(value):
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def write_file(path, text, mode=0o644):
    """Replace a file atomically, so git or ssh never read half of it."""
    os.makedirs(os.path.dirname(path), mode=0o700, exist_ok=True)
    handle, temporary = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".stillo-")
    with os.fdopen(handle, "w") as stream:
        stream.write(text)
    os.chmod(temporary, mode)
    os.replace(temporary, path)


def home_relative(path):
    return "~/" + os.path.relpath(path, HOME) if path.startswith(HOME + os.sep) else path


# ---- Searches, filters and notifications: plain functions, so check.py can try them without GitHub ----------
def repo_patterns(text):
    """`acme/app, octo/*` from Settings as lower-case patterns; `octo` alone means `octo/*`."""
    patterns = []
    for word in re.split(r"[,\s]+", text or ""):
        word = word.strip().strip("/").lower()
        if word.startswith("https://github.com/"):
            word = word[len("https://github.com/"):]
        if word and re.fullmatch(r"[a-z0-9_.-]+(/([a-z0-9_.-]+|\*))?", word):
            patterns.append(word if "/" in word else word + "/*")
    return patterns


def repo_scope(patterns):
    """The search qualifiers for those patterns (GitHub ORs repo: and user: with each other)."""
    return "".join(f" user:{p[:-2]}" if p.endswith("/*") else f" repo:{p}" for p in patterns)


def repo_matches(patterns, name):
    name = (name or "").lower()
    return not patterns or any(fnmatch.fnmatchcase(name, p) for p in patterns)


def plan_searches(login, settings, widget, events):
    """{alias: (search, how many, fields)} for one GraphQL query: the widget's searches, scoped to its
    repositories, and the unscoped ones whose changes become notifications (filtered afterwards, so a
    notification scope can differ from the widget's)."""
    get = settings.get
    found = {}
    base = "is:open archived:false"
    if widget:
        scope = repo_scope(repo_patterns(get("widget-repos", "")))
        teams = get("widget-reviews", "personal") == "teams"
        found["reviews"] = (f"{base} is:pr {'review-requested' if teams else 'user-review-requested'}:{login}{scope}",
                            20, "pr")
        found["mine"] = (f"{base} is:pr author:{login}{scope}", 20, "pr")
        if get("widget-pulls", "author") == "assigned":
            found["assigned_pulls"] = (f"{base} is:pr assignee:{login} -author:{login}{scope}", 20, "pr")
        found["issues"] = (f"{base} is:issue assignee:{login}{scope}", 6, "issue")
        if teams and get("widget-unread", "personal") == "personal":
            found["direct"] = (f"{base} is:pr user-review-requested:{login}", 50, "brief")
    if events:
        on = lambda key: bool(get(key, False))
        if on("notify-review-requested") or on("notify-team-reviews"):
            found["ev_direct"] = (f"{base} is:pr user-review-requested:{login}", 50, "brief")
        if on("notify-team-reviews"):
            found["ev_team"] = (f"{base} is:pr review-requested:{login}", 50, "brief")
        if on("notify-assigned") or on("notify-comments-assigned"):
            found["ev_assigned"] = (f"{base} assignee:{login}", 30, "event")
        if on("notify-comments-mine") or on("notify-reviews") or on("notify-checks"):
            found["ev_mine"] = (f"{base} is:pr author:{login}", 30, "event")
        if on("notify-merged"):
            found["ev_merged"] = (f"is:pr is:merged author:{login} sort:updated-desc", 10, "brief")
    return found


def graphql_query(searches):
    names = sorted(searches)
    head = ", ".join(f"${n}: String!" for n in names)
    body = " ".join(f"{n}: search(query: ${n}, type: ISSUE, first: {searches[n][1]}) "
                    f"{{ issueCount nodes {{ {FIELDS[searches[n][2]]} }} }}" for n in names)
    return f"query({head}) {{ {body} }}"


def web_url(api_url):
    """https://api.github.com/repos/o/r/pulls/7 → https://github.com/o/r/pull/7 (issues alike)."""
    match = re.match(r"https://api\.github\.com/repos/([^/]+/[^/]+)/(pulls|issues)/(\d+)", api_url or "")
    if not match:
        return "https://github.com/notifications"
    return f"https://github.com/{match.group(1)}/{'pull' if match.group(2) == 'pulls' else 'issues'}/{match.group(3)}"


def snapshot(data, notifications):
    """What the next check compares with, per kind of event; a kind absent here is not being watched."""
    nodes = lambda name: [n for n in (data.get(name) or {}).get("nodes") or [] if n and n.get("url")]
    shot = {}
    for name in ("ev_direct", "ev_team", "ev_merged", "ev_assigned", "ev_mine"):
        if name in data:
            shot[name] = {n["url"]: n for n in nodes(name)}
    if isinstance(notifications, list):
        shot["mentions"] = {t.get("id"): t for t in notifications
                            if isinstance(t, dict) and t.get("reason") == "mention" and t.get("id")}
    return shot


def find_events(login, before, after, settings):
    """Notifications for what changed between two snapshots: [(summary, body, url)]. A kind of event seen
    for the first time only sets what later checks compare with."""
    get = settings.get
    on = lambda key: bool(get(key, False))
    patterns = repo_patterns(get("notify-repos", ""))
    events, done = [], set()

    def where(node):
        return f'{node["repository"]["nameWithOwner"]} #{node["number"]}'

    def add(summary, node, url, text=None):
        if url in done or not repo_matches(patterns, node.get("repository", {}).get("nameWithOwner")):
            return
        done.add(url)
        events.append((summary, f'{node.get("title", "")}\n{where(node) if text is None else text}', url))

    def new(kind):
        if kind not in before or kind not in after:
            return []
        return [n for url, n in after[kind].items() if url not in before[kind]]

    def kind_of(node):
        return "Pull request" if "/pull/" in node["url"] else "Issue"

    if on("notify-review-requested"):
        for node in new("ev_direct"):
            add("Review requested", node, node["url"])
    if on("notify-team-reviews"):
        direct = after.get("ev_direct", {})
        for node in new("ev_team"):
            if node["url"] not in direct:
                add("Review requested from your team", node, node["url"])
    if on("notify-assigned"):
        for node in new("ev_assigned"):
            add(f"{kind_of(node)} assigned to you", node, node["url"])

    def comments(kind):
        if kind not in before or kind not in after:
            return
        for url, node in after[kind].items():
            old = before[kind].get(url)
            count = (node.get("comments") or {}).get("totalCount", 0)
            last = ((node.get("comments") or {}).get("nodes") or [None])[-1]
            if old is None or not last or count <= (old.get("comments") or {}).get("totalCount", 0):
                continue
            author = (last.get("author") or {}).get("login") or "Someone"
            if author.lower() == login.lower():
                continue
            text = " ".join((last.get("bodyText") or "").split())
            text = text[:137] + "…" if len(text) > 140 else text
            add(f"{author} commented", node, last.get("url") or url, text or where(node))

    if on("notify-comments-assigned"):
        comments("ev_assigned")
    if on("notify-comments-mine"):
        comments("ev_mine")
    if on("notify-reviews") and "ev_mine" in before and "ev_mine" in after:
        seen = {r.get("id") for n in before["ev_mine"].values() for r in (n.get("latestReviews") or {}).get("nodes") or []}
        for node in after["ev_mine"].values():
            for review in (node.get("latestReviews") or {}).get("nodes") or []:
                author = (review.get("author") or {}).get("login") or "Someone"
                if review.get("id") in seen or author.lower() == login.lower():
                    continue
                if review.get("state") == "APPROVED":
                    add(f"{author} approved your pull request", node, review.get("url") or node["url"])
                elif review.get("state") == "CHANGES_REQUESTED":
                    add(f"{author} requested changes", node, review.get("url") or node["url"])
    if on("notify-checks") and "ev_mine" in before and "ev_mine" in after:
        for url, node in after["ev_mine"].items():
            state = pr_checks(node)
            old = before["ev_mine"].get(url)
            if state in FAILING and (old is None or pr_checks(old) not in FAILING):
                add("Checks failed", node, url + "/checks")
    if on("notify-merged"):
        for node in new("ev_merged"):
            add("Pull request merged", node, node["url"])
    if on("notify-mentions") and "mentions" in before and "mentions" in after:
        for key, thread in after["mentions"].items():
            old = before["mentions"].get(key)
            if old and old.get("updated_at") == thread.get("updated_at"):
                continue
            subject, repo = thread.get("subject") or {}, (thread.get("repository") or {}).get("full_name", "")
            node = {"title": subject.get("title", ""), "repository": {"nameWithOwner": repo}}
            url = web_url(subject.get("url"))
            add(f"Mentioned in {repo}" if repo else "You were mentioned", node, url, repo)
    return events


def pr_checks(pr):
    try:
        return pr["commits"]["nodes"][0]["commit"]["statusCheckRollup"]["state"]
    except (KeyError, IndexError, TypeError):
        return None



class Accounts:
    def __init__(self):
        self.gh = os.environ.get("STILLO_GITHUB_ACCOUNTS_GH") or shutil.which("gh")
        self.git = shutil.which("git")
        self.state = configparser.ConfigParser(interpolation=None)
        self.state.optionxform = str
        self.state.read(STATE)
        self.logins, self.active = [], None
        self.fetching = set()
        self.login = None
        self.bus = None
        self.monitor = None
        self.plugin = None
        self.indicator = None
        self.widget = None
        self.widget_settings = None
        self.overview = None        # {"login", "at", "data", "error"} of what the widget shows
        self.overview_busy = None   # the login being fetched
        self.overview_urls = {}
        self.extension_busy = False
        self.seen = {}        # per account, what the last check found, to notify about what is new
        self.note_urls = {}   # notification ID → the page a click opens
        self.timer = None

    # ---- State --------------------------------------------------------------------------------
    @property
    def managed(self):
        return self.state.getboolean("General", "ManageGitAndSsh", fallback=True)

    def profile(self, login):
        section = self.state[login] if self.state.has_section(login) else {}
        return section.get("Name", ""), section.get("Email", ""), section.get("SshKey", "")

    def save(self):
        lines = []
        for section in self.state.sections():
            lines.append(f"[{section}]")
            lines += [f"{key}={value}" for key, value in self.state[section].items()]
            lines.append("")
        write_file(STATE, "\n".join(lines), 0o600)

    def read_gh(self):
        try:
            with open(GH_HOSTS) as stream:
                host = read_yaml_maps(stream.read()).get(HOST, {})
        except OSError:
            host = {}
        users = host.get("users") if isinstance(host.get("users"), dict) else {}
        logins = list(users)
        active = host.get("user") if isinstance(host.get("user"), str) else None
        if active and active not in logins:  # gh before multi-account support had one user and no list
            logins.insert(0, active)
        self.logins, self.active = logins, active

    # ---- Applying the active account ----------------------------------------------------------
    def run(self, *argv, env=None):
        return subprocess.run(argv, capture_output=True, text=True, env=env, timeout=30)

    def git_global(self, *args):
        return self.run(self.git, "config", "--global", *args) if self.git else None

    def apply(self):
        """Rewrite the managed files for the active account. Only Stillo's own files change here."""
        name, email, key = self.profile(self.active) if self.active else ("", "", "")
        text = ["# Managed by Stillo GitHub Accounts for the active account. Changes here are overwritten.",
                "# Edit accounts in Settings → Accounts. The name and email are written to ~/.gitconfig itself."]
        if self.gh:
            # The same lines `gh auth setup-git` writes: gh answers with the active account's token.
            for url in ("https://github.com", "https://gist.github.com"):
                text += [f'[credential "{url}"]', "\thelper =",
                         "\thelper = " + gitconfig_value(f"!{shlex.quote(self.gh)} auth git-credential")]
        write_file(GIT_INCLUDE, "\n".join(text) + "\n")

        ssh = ["# Managed by Stillo GitHub Accounts for the active account. Changes here are overwritten."]
        if self.active and key:
            ssh += [f"# Active account: {self.active}", "Host github.com ssh.github.com",
                    f'\tIdentityFile "{key}"', "\tIdentitiesOnly yes"]
        write_file(SSH_INCLUDE, "\n".join(ssh) + "\n", 0o600)
        self.hook_up()
        self.write_identity(name, email)

    # The keys a switch writes into the global git config, and where their saved originals live.
    IDENTITY = (("user.name", "OriginalName"), ("user.email", "OriginalEmail"),
                ("user.signingkey", "OriginalSigningKey"), ("gpg.format", "OriginalGpgFormat"))

    def signing_key(self, login):
        return self.state.get(login, "SigningKey", fallback="") if self.state.has_section(login) else ""

    @staticmethod
    def signing_format(key):
        """ssh for an SSH public key (a .pub file or a key line), openpgp for a GPG key ID."""
        return "ssh" if key.endswith(".pub") or key.startswith(("ssh-", "sk-ssh-", "ecdsa-", "key::")) else "openpgp"

    def write_identity(self, name, email):
        """Put the active account's name, email and signing key in the global git config itself, so
        ~/.gitconfig and `git config --global user.name` show the account in use. The values that were there
        before the first switch are kept in the state file: an account without its own signing key gets the
        original one back, and turning management off restores all of them."""
        if not self.managed or not self.git or not self.active:
            return
        general = self.general()
        if general.get("SavedIdentity") != "true":
            for key, option in self.IDENTITY:
                result = self.git_global("--get", key)
                general[option] = result.stdout.strip() if result and result.returncode == 0 else ""
            general["SavedIdentity"] = "true"
            self.save()
        signing = self.signing_key(self.active)
        wanted = {"user.name": name, "user.email": email,
                  "user.signingkey": signing or general.get("OriginalSigningKey", ""),
                  "gpg.format": self.signing_format(signing) if signing else general.get("OriginalGpgFormat", "")}
        for key, value in wanted.items():
            current = self.git_global("--get", key)
            current = current.stdout.strip() if current and current.returncode == 0 else ""
            if value and current != value:
                self.git_global(key, value)
            elif not value and current and key in ("user.signingkey", "gpg.format"):
                self.unset_global(key)

    def restore_identity(self):
        general = self.general()
        if general.get("SavedIdentity") != "true" or not self.git:
            return
        for key, option in self.IDENTITY:
            value = general.get(option, "")
            current = self.git_global("--get", key)
            current = current.stdout.strip() if current and current.returncode == 0 else ""
            if value and value != current:
                self.git_global(key, value)
            elif not value and current:
                self.unset_global(key)
        for _, option in self.IDENTITY:
            self.state.remove_option("General", option)
        self.state.remove_option("General", "SavedIdentity")
        self.save()

    def unset_global(self, key):
        """Unset a key, and drop its section if that leaves it empty, so ~/.gitconfig reads as before."""
        self.git_global("--unset-all", key)
        section = key.rsplit(".", 1)[0]
        left = self.git_global("--get-regexp", "^" + re.escape(section) + r"\.")
        if left is not None and left.returncode != 0:  # nothing left in it
            self.git_global("--remove-section", section)

    def set_signing_key(self, login, key):
        key = key.strip()
        if key.endswith(".pub") and not os.path.isfile(os.path.expanduser(key)):
            return f"{key} does not exist."
        if not self.state.has_section(login):
            self.state.add_section(login)
        if key:
            self.state[login]["SigningKey"] = key
        else:
            self.state.remove_option(login, "SigningKey")
        self.save()
        self.refresh()
        return None

    def signing_keys(self):
        """Keys Settings offers: SSH public keys in ~/.ssh and GPG secret keys, as (value, label)."""
        keys = [(path + ".pub", os.path.basename(path) + ".pub (SSH)") for path in self.ssh_keys()]
        gpg = shutil.which("gpg")
        if gpg:
            try:
                out = subprocess.run([gpg, "--batch", "--list-secret-keys", "--with-colons"], capture_output=True,
                                     text=True, timeout=5).stdout
            except (OSError, subprocess.TimeoutExpired):
                out = ""
            key_id = None
            for line in out.splitlines():
                fields = line.split(":")
                if fields[0] == "sec":
                    key_id = fields[4]
                elif fields[0] == "uid" and key_id:
                    keys.append((key_id, f"{fields[9]} ({key_id[-8:]}, GPG)"))
                    key_id = None
        return keys

    def general(self):
        if not self.state.has_section("General"):
            self.state.add_section("General")
        return self.state["General"]

    def any_ssh_key(self):
        return any(self.profile(login)[2] for login in self.logins)

    def hook_up(self):
        if not self.managed:
            return
        result = self.git_global("--get-all", "include.path")
        paths = [os.path.expanduser(p) for p in result.stdout.splitlines()] if result else []
        if self.git and GIT_INCLUDE not in paths:
            self.git_global("--add", "include.path", GIT_INCLUDE)
        if self.any_ssh_key() and not self.ssh_hooked():
            try:
                with open(SSH_CONFIG) as stream:
                    current = stream.read()
                mode = os.stat(SSH_CONFIG).st_mode & 0o777
            except FileNotFoundError:
                current, mode = "", 0o600
            # First, because ssh takes the first value it finds for each option.
            write_file(SSH_CONFIG, f"{MARK}\nInclude {home_relative(SSH_INCLUDE)}\n\n" + current, mode)

    def ssh_hooked(self):
        try:
            with open(SSH_CONFIG) as stream:
                return any(self.is_our_include(line) for line in stream)
        except OSError:
            return False

    @staticmethod
    def is_our_include(line):
        words = line.split()
        return len(words) == 2 and words[0].lower() == "include" and os.path.expanduser(words[1]) == SSH_INCLUDE

    def unhook(self):
        self.restore_identity()
        if self.git:
            self.git_global("--fixed-value", "--unset-all", "include.path", GIT_INCLUDE)
        if self.ssh_hooked():
            with open(SSH_CONFIG) as stream:
                lines = stream.read().splitlines(keepends=True)
            mode = os.stat(SSH_CONFIG).st_mode & 0o777
            kept, skip_blank = [], False
            for line in lines:
                if line.strip() == MARK or self.is_our_include(line):
                    skip_blank = True
                    continue
                if skip_blank and not line.strip():
                    skip_blank = False
                    continue
                skip_blank = False
                kept.append(line)
            write_file(SSH_CONFIG, "".join(kept), mode)

    # ---- Actions ------------------------------------------------------------------------------
    def switch(self, login):
        if login == self.active:
            return None
        if login not in self.logins:
            return f"{login} is not signed in to {HOST}."
        if not self.gh:
            return "The GitHub CLI (gh) is not installed."
        result = self.run(self.gh, "auth", "switch", "--hostname", HOST, "--user", login)
        if result.returncode:
            return (result.stderr or result.stdout).strip() or "gh could not switch accounts."
        self.refresh()
        self.notify(f"GitHub account: {login}", "Git, SSH and gh now use this account.")
        return None

    def update(self, login, name, email, key):
        if not self.state.has_section(login):
            self.state.add_section(login)
        for option, value in (("Name", name), ("Email", email), ("SshKey", key)):
            value = value.strip().replace("\n", " ")
            if value:
                self.state[login][option] = value
            else:
                self.state.remove_option(login, option)
        self.save()
        self.refresh()

    def set_managed(self, value):
        if not self.state.has_section("General"):
            self.state.add_section("General")
        self.state["General"]["ManageGitAndSsh"] = "true" if value else "false"
        self.save()
        if value:
            self.apply()
        else:
            self.unhook()
        self.changed()

    def remove(self, login):
        if not self.gh:
            return "The GitHub CLI (gh) is not installed."
        logout = [self.gh, "auth", "logout", "--hostname", HOST, "--user", login]
        result = self.run(*logout)
        # Newer gh versions revoke the token first and keep the account when that fails. A 404 means GitHub no
        # longer knows the token, so there is nothing left to revoke.
        if result.returncode and "--no-revoke" in result.stderr and "HTTP 404" in result.stderr:
            result = self.run(*logout, "--no-revoke")
        if result.returncode:
            return (result.stderr or result.stdout).strip() or "gh could not sign out."
        self.refresh()
        return None

    def add(self):
        """Sign in another account with gh's browser (device) flow. Without a terminal gh prints a one-time
        code and the verification URL, then waits for the browser; Settings shows both in a dialog."""
        if not self.gh:
            return "The GitHub CLI (gh) is not installed."
        if self.login:
            return None
        launcher = Gio.SubprocessLauncher.new(Gio.SubprocessFlags.STDIN_PIPE | Gio.SubprocessFlags.STDOUT_PIPE
                                              | Gio.SubprocessFlags.STDERR_MERGE)
        launcher.setenv("GH_PROMPT_DISABLED", "1", True)
        launcher.unsetenv("GH_TOKEN")
        launcher.unsetenv("GITHUB_TOKEN")
        launcher.setenv("BROWSER", "true", True)  # Settings opens the page after showing the code
        try:
            process = launcher.spawnv([self.gh, "auth", "login", "--hostname", HOST, "--git-protocol", "https",
                                       "--web", "--skip-ssh-key"])
        except GLib.Error as error:
            return error.message
        self.login = {"process": process, "code": "", "url": "", "output": []}
        stream = Gio.DataInputStream.new(process.get_stdout_pipe())
        stream.read_line_async(GLib.PRIORITY_DEFAULT, None, self.login_line, stream)
        process.wait_async(None, self.login_done)
        self.login_changed()
        return None

    def login_line(self, stream, result, data):
        try:
            line, _ = stream.read_line_finish_utf8(result)
        except GLib.Error:
            line = None
        if line is None or not self.login:
            return
        self.login["output"].append(line)
        code = re.search(r"one-time code:\s*([A-Z0-9]{4}-[A-Z0-9]{4})", line)
        url = re.search(r"(https://\S+/login/device\S*)", line)
        if code:
            self.login["code"] = code.group(1)
        if url:
            self.login["url"] = url.group(1)
        if code or url:
            self.login_changed()
        stream.read_line_async(GLib.PRIORITY_DEFAULT, None, self.login_line, stream)

    def login_done(self, process, result):
        try:
            process.wait_finish(result)
        except GLib.Error:
            pass
        ok = process.get_if_exited() and process.get_exit_status() == 0
        output = [l for l in (self.login or {}).get("output", []) if l.strip() and "clipboard" not in l.lower()]
        cancelled = bool(self.login and self.login.get("cancelled"))
        self.login = None
        message = "" if ok or cancelled else (output[-1].strip(" !X✗") if output else "gh could not sign in.")
        if self.bus:
            self.bus.emit_signal(None, "/org/stillo/GitHubAccounts", "org.stillo.GitHubAccounts1",
                                 "LoginFinished", GLib.Variant("(bs)", (ok, message)))
        self.login_changed()
        self.refresh()
        if ok:
            self.notify(f"Signed in to GitHub as {self.active}", "This account is now active.")

    def cancel_login(self):
        if self.login:
            self.login["cancelled"] = True
            self.login["process"].send_signal(signal.SIGTERM)

    def login_state(self):
        login = self.login or {}
        return bool(self.login), login.get("code", ""), login.get("url", "")

    def login_changed(self):
        if self.bus:
            self.bus.emit_signal(None, "/org/stillo/GitHubAccounts", "org.stillo.GitHubAccounts1",
                                 "LoginChanged", GLib.Variant("(bss)", self.login_state()))

    def ssh_keys(self):
        folder = os.path.join(HOME, ".ssh")
        try:
            names = sorted(os.listdir(folder))
        except OSError:
            return []
        return [os.path.join(folder, n[:-4]) for n in names
                if n.endswith(".pub") and os.path.isfile(os.path.join(folder, n[:-4]))]

    def fetch_profile(self, login):
        """Fill in a new account's name and noreply email from its GitHub profile, once."""
        if OFFLINE or not self.gh or login in self.fetching:
            return
        self.fetching.add(login)
        token = self.run(self.gh, "auth", "token", "--hostname", HOST, "--user", login)
        if token.returncode or not token.stdout.strip():
            return
        env = dict(os.environ, GH_TOKEN=token.stdout.strip(), GH_HOST=HOST)
        launcher = Gio.SubprocessLauncher.new(Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_SILENCE)
        for key, value in env.items():
            launcher.setenv(key, value, True)
        process = launcher.spawnv([self.gh, "api", "user"])
        process.communicate_utf8_async(None, None, self.profile_fetched, login)

    def profile_fetched(self, process, result, login):
        try:
            _, out, _ = process.communicate_utf8_finish(result)
            user = json.loads(out or "{}")
        except (GLib.Error, ValueError):
            return
        if not user.get("login"):
            return
        name, email, key = self.profile(login)
        name = name or user.get("name") or user["login"]
        email = email or user.get("email") or f'{user["id"]}+{user["login"]}@users.noreply.github.com'
        self.update(login, name, email, key)

    # ---- Refresh and notifications ------------------------------------------------------------
    @property
    def browser_switch(self):
        """Whether the browser extension is wanted (Settings → Plugins or Settings → Accounts): it is then
        installed through browser policy, and github.com follows a switch."""
        return bool(self.plugin.settings.get("browser-switch", False)) if self.plugin else False

    @staticmethod
    def extension_installed():
        return any(os.path.exists(os.path.join(POLICY_ROOT, d, POLICY_NAME)) for d in POLICY_DIRS)

    def settings_changed(self, keys):
        if "browser-switch" in keys:
            self.sync_extension()
            self.changed()  # the browser host asks again
        if "interval" in keys:
            self.schedule()
        if any(key.startswith(("widget-", "notify-")) for key in keys):
            self.overview_refresh(force=True)  # other searches, or a notification to start watching

    def sync_extension(self):
        """Add or remove the extension's browser policy to match the setting, through the pkexec helper."""
        want = self.browser_switch
        if want == self.extension_installed() or self.extension_busy:
            return
        argv = shlex.split(EXTENSION_HELPER) + ["install" if want else "remove"]
        try:
            process = Gio.Subprocess.new(argv, Gio.SubprocessFlags.STDERR_PIPE)
        except GLib.Error as error:
            self.extension_done(None, None, want, error.message)
            return
        self.extension_busy = True
        process.communicate_utf8_async(None, None, self.extension_done, want)

    def extension_done(self, process, result, want, problem=None):
        self.extension_busy = False
        if process is not None:
            try:
                _, _, err = process.communicate_utf8_finish(result)
                if not process.get_successful():
                    problem = "Not allowed." if process.get_exit_status() in (126, 127) else (err or "").strip()
            except GLib.Error as error:
                problem = error.message
        if problem is not None and want:
            self.plugin.settings.set("browser-switch", False)  # the switch shows what is really there
            self.changed()
            self.notify("The GitHub extension was not added", problem or "The browser policy could not be written.")
        elif problem is not None:
            self.notify("The GitHub extension is still in your browsers", problem or "Try turning it off again.")
        elif self.browser_switch != self.extension_installed():
            self.sync_extension()  # the switch moved again while the helper ran

    def refresh(self):
        self.read_gh()
        if self.managed:
            self.apply()
        for login in self.logins:
            if not all(self.profile(login)[:2]):
                self.fetch_profile(login)
        self.update_indicator()
        self.overview_refresh()
        self.changed()

    def changed(self):
        if self.bus:
            self.bus.emit_signal(None, "/org/stillo/GitHubAccounts", "org.stillo.GitHubAccounts1", "Changed", None)

    def notify(self, summary, body):
        if not self.bus:
            return
        self.bus.call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                      "org.freedesktop.Notifications", "Notify",
                      GLib.Variant("(susssasa{sv}i)", ("GitHub Accounts", 0, "avatar-default-symbolic",
                                                       summary, body, [], {}, 3000)),
                      None, Gio.DBusCallFlags.NONE, 1000, None, None)

    def hosts_changed(self, monitor, file, other, event):
        if file.get_basename() == "hosts.yml" and event in (Gio.FileMonitorEvent.CHANGES_DONE_HINT,
                                                            Gio.FileMonitorEvent.CREATED,
                                                            Gio.FileMonitorEvent.DELETED,
                                                            Gio.FileMonitorEvent.RENAMED,
                                                            Gio.FileMonitorEvent.MOVED_IN):
            self.refresh()

    # ---- Top bar: a tinted GitHub mark with a quick-switch menu ---------------------------------
    def color(self, login):
        """The account's colour from Settings, or a stable default for an account that has none yet."""
        chosen = self.state.get(login, "Color", fallback="") if self.state.has_section(login) else ""
        if COLOR_RE.match(chosen):
            return chosen.upper()
        taken = {self.state.get(l, "Color", fallback="").upper() for l in self.logins if self.state.has_section(l)}
        index = self.logins.index(login) if login in self.logins else 0
        free = [c for c in COLORS if c not in taken] or COLORS
        return free[index % len(free)]

    def set_color(self, login, color):
        if not COLOR_RE.match(color):
            return f"{color} is not a colour like #0A84FF."
        if not self.state.has_section(login):
            self.state.add_section(login)
        self.state[login]["Color"] = color.upper()
        self.save()
        self.update_indicator()
        self.overview_render()
        self.changed()
        return None

    @staticmethod
    def mark_svg(color):
        return (f'<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">'
                f'<path fill="{color}" fill-rule="evenodd" d="{MARK_PATH}"/></svg>\n')

    def mark_file(self, color):
        """An SVG of the mark in this colour; the top bar loads an icon given as an absolute path."""
        path = os.path.join(CACHE, f"github-mark-{color.lstrip('#').lower()}.svg")
        if not os.path.exists(path):
            write_file(path, self.mark_svg(color))
        return path

    def mark_png(self, color, size=16):
        """PNG bytes of the mark for a menu row (dbusmenu icon-data), or None without GdkPixbuf."""
        if not GdkPixbuf:
            return None
        try:
            loader = GdkPixbuf.PixbufLoader.new_with_type("svg")
            loader.set_size(size, size)
            loader.write(self.mark_svg(color).encode())
            loader.close()
            ok, data = loader.get_pixbuf().save_to_bufferv("png", [], [])
            return bytes(data) if ok else None
        except GLib.Error:
            return None

    def menu_rows(self):
        rows = []
        for login in self.logins:
            name, email, _ = self.profile(login)
            rows.append(stillo.MenuItem(login, on_click=lambda l=login: self.menu_switch(l),
                                        checked=login == self.active, radio=True,
                                        icon_data=self.mark_png(self.color(login))))
        if not self.logins:
            rows.append(stillo.MenuItem("No account signed in", enabled=False))
        rows += [stillo.MenuItem.divider(),
                 stillo.MenuItem("Add GitHub Account…", on_click=self.menu_add),
                 stillo.MenuItem("Manage Accounts…", on_click=self.open_settings)]
        return rows

    def update_indicator(self):
        if not self.indicator:
            return
        color = self.color(self.active) if self.active else "#8E8E93"
        self.indicator.set_icon(self.mark_file(color))
        name, email, _ = self.profile(self.active) if self.active else ("", "", "")
        tip = f"{self.active} · {email}" if self.active and email else (self.active or "No account signed in")
        self.indicator.set_tooltip(tip)
        self.indicator.set_title(f"GitHub: {self.active}" if self.active else "GitHub")
        self.indicator.refresh_menu()

    def menu_switch(self, login):
        error = self.switch(login)
        if error:
            self.notify("Could not switch GitHub account", error)
            self.update_indicator()

    def menu_add(self):
        error = self.add()
        if error:
            self.notify("Could not add a GitHub account", error)
        self.open_settings()  # the one-time code dialog lives on the Accounts page

    def open_settings(self, *_):
        try:
            subprocess.Popen(["stillo-settings", "--page", "accounts"], start_new_session=True)
        except OSError as error:
            self.notify("Could not open Settings", str(error))


    # ---- Desktop widget: what needs you on GitHub ---------------------------------------------
    @staticmethod
    def tint(color):
        """The widget tint nearest an account colour."""
        rgb = lambda c: tuple(int(c[i:i + 2], 16) for i in (1, 3, 5))
        r, g, b = rgb(color)
        return min(TINTS, key=lambda name: sum((x - y) ** 2 for x, y in zip(rgb(TINTS[name]), (r, g, b))))

    def overview_wanted(self):
        """True while the widget is on the desktop, so a plugin kept in the top bar makes no API calls."""
        if not self.widget_settings:
            return True
        if not self.widget_settings.get_boolean("show-widgets"):
            return False
        placement = self.widget_settings.get_value("placement").unpack()
        return placement.get(PLUGIN_ID, "top-bar") in ("desktop", "both")

    def events_wanted(self):
        """True while any GitHub notification is turned on in Settings."""
        settings = self.plugin.settings if self.plugin else {}
        return any(settings.get(key) is True for key in list(settings.keys()) if key.startswith("notify-"))

    def setting(self, key, fallback=""):
        return self.plugin.settings.get(key, fallback) if self.plugin else fallback

    def overview_refresh(self, force=False):
        if not self.widget:
            return
        login, shown = self.active, self.overview
        if not login or not (self.overview_wanted() or self.events_wanted()):
            self.overview_render()
            return
        if shown and shown["login"] == login and not force and time.monotonic() - shown["at"] < OVERVIEW_FRESH:
            return
        if shown and shown["login"] != login:
            self.overview = None
        if self.overview_busy != login:
            self.overview_fetch(login)
        self.overview_render()

    def overview_tick(self):
        self.overview_refresh(force=True)
        return GLib.SOURCE_CONTINUE

    def schedule(self):
        """Ask GitHub every few minutes, as often as Settings says."""
        if self.timer:
            GLib.source_remove(self.timer)
        minutes = self.setting("interval", 3)
        minutes = minutes if isinstance(minutes, (int, float)) and minutes > 0 else 3
        self.timer = GLib.timeout_add_seconds(max(60, int(minutes * 60)), self.overview_tick)

    def overview_fetch(self, login):
        """One GraphQL query with every search the widget and the notifications need, and the unread
        notifications when the widget counts them or mentions are wanted."""
        self.overview_busy = login
        widget, events = self.overview_wanted(), self.events_wanted()
        searches = plan_searches(login, self.plugin.settings, widget, events)
        want_rest = widget or bool(self.setting("notify-mentions", False))
        if OVERVIEW_FIXTURE:
            try:
                with open(OVERVIEW_FIXTURE) as stream:
                    fixture = json.load(stream)
                replies = (json.dumps(fixture.get("graphql")),
                           json.dumps(fixture.get("notifications", [])) if want_rest else None, None)
            except (OSError, ValueError) as error:
                replies = (None, None, str(error))
            GLib.idle_add(lambda: self.overview_loaded(login, *replies) and False)
            return
        token = self.run(self.gh, "auth", "token", "--hostname", HOST, "--user", login) if self.gh else None
        if not token or token.returncode or not token.stdout.strip():
            self.overview_loaded(login, None, None, "gh has no token for this account. Sign in again in Settings.")
            return
        launcher = Gio.SubprocessLauncher.new(Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_PIPE)
        for key, value in dict(GH_TOKEN=token.stdout.strip(), GH_HOST=HOST, GH_PROMPT_DISABLED="1",
                               GH_NO_UPDATE_NOTIFIER="1").items():
            launcher.setenv(key, value, True)
        jobs = {}
        if searches:
            argv = [self.gh, "api", "graphql", "-f", "query=" + graphql_query(searches)]
            for name, (search, _, _) in searches.items():
                argv += ["-f", f"{name}={search}"]
            jobs["graphql"] = argv
        if want_rest:
            jobs["notifications"] = [self.gh, "api", "notifications?per_page=50"]
        if not jobs:
            GLib.idle_add(lambda: self.overview_loaded(login, "{}", None, None) and False)
            return
        replies = {}

        def finished(process, result, name):
            try:
                ok, out, err = process.communicate_utf8_finish(result)
                replies[name] = out if process.get_successful() else (None, (err or "").strip().splitlines()[-1:])
            except GLib.Error as error:
                replies[name] = (None, [error.message])
            if len(replies) < len(jobs):
                return
            problem = next((r[1] for r in replies.values() if isinstance(r, tuple)), None)
            if problem is not None:
                self.overview_loaded(login, None, None, " ".join(problem) or "GitHub did not answer.")
            else:
                self.overview_loaded(login, replies.get("graphql", "{}"), replies.get("notifications"), None)

        try:
            for name, argv in jobs.items():
                launcher.spawnv(argv).communicate_utf8_async(None, None, finished, name)
        except GLib.Error as error:
            self.overview_busy = None
            self.overview_loaded(login, None, None, error.message)

    @staticmethod
    def overview_parse(graphql, notifications, settings=None):
        """What the widget shows, filtered as Settings says, and the raw answers for the notifications."""
        get = (settings or {}).get
        data = json.loads(graphql)
        data = data.get("data", data) if isinstance(data, dict) else {}
        data = data if isinstance(data, dict) else {}
        patterns = repo_patterns(get("widget-repos", ""))

        def entries(name):
            found = data.get(name) or {}
            nodes = [n for n in found.get("nodes") or [] if n and n.get("url")]
            kept = [n for n in nodes if repo_matches(patterns, (n.get("repository") or {}).get("nameWithOwner"))]
            # GitHub already scoped the search; this only matters for answers that were not (fixtures).
            return max(0, found.get("issueCount", 0) - (len(nodes) - len(kept))), kept

        reviews, mine, issues = entries("reviews"), entries("mine"), entries("issues")
        if get("widget-pulls", "author") == "assigned" and "assigned_pulls" in data:
            more = entries("assigned_pulls")
            urls = {pr["url"] for pr in mine[1]}
            mine = (mine[0] + more[0], mine[1] + [pr for pr in more[1] if pr["url"] not in urls])
        for pr in mine[1]:
            pr["checks"] = pr_checks(pr)
        unread = json.loads(notifications) if notifications else []
        unread = unread if isinstance(unread, list) else []
        counted = [t for t in unread if isinstance(t, dict)
                   and repo_matches(patterns, (t.get("repository") or {}).get("full_name"))]
        if get("widget-unread", "personal") == "personal":
            # Team mentions and review requests to your teams are not about you.
            direct = data.get("direct") if "direct" in data else data.get("reviews")
            direct = {n.get("url") for n in (direct or {}).get("nodes") or [] if n}
            counted = [t for t in counted if t.get("reason") != "team_mention"
                       and (t.get("reason") != "review_requested"
                            or web_url((t.get("subject") or {}).get("url")) in direct)]
        return {"reviews": reviews, "mine": mine, "issues": issues,
                "unread": len(counted), "unread_more": len(unread) >= 50 and len(counted) == len(unread),
                "raw": data, "notifications": unread if notifications else None}

    def overview_loaded(self, login, graphql, notifications, error):
        if self.overview_busy == login:
            self.overview_busy = None
        if login != self.active:  # switched while fetching
            self.overview_refresh(force=True)
            return True
        data = None
        if graphql is not None and error is None:
            try:
                data = self.overview_parse(graphql, notifications, self.plugin.settings if self.plugin else None)
            except (ValueError, AttributeError, TypeError):
                error = "GitHub sent something unexpected."
        if data is not None:
            self.notice_changes(login, data)
        if data is None and self.overview and self.overview["login"] == login:
            data = self.overview["data"]  # keep showing the last good overview
        self.overview = {"login": login, "at": time.monotonic(), "data": data, "error": error,
                         "time": time.strftime("%H:%M")}
        self.overview_render()
        return True

    # ---- Notifications about GitHub activity ---------------------------------------------------
    def notice_changes(self, login, data):
        """Compare with the previous check of this account and notify about what is new. The first check
        after a start, an account switch or turning a notification on only remembers what is there."""
        mentions = data["notifications"] if self.setting("notify-mentions", False) else None
        after = snapshot(data["raw"], mentions)
        before = self.seen.get(login)
        self.seen[login] = after
        if before is None or not self.events_wanted():
            return
        events = find_events(login, before, after, self.plugin.settings)
        if len(events) > NOTIFY_AT_ONCE:
            rest = len(events) - (NOTIFY_AT_ONCE - 1)
            events = events[:NOTIFY_AT_ONCE - 1] + [(f"{rest} more updates on GitHub",
                                                      "Open your GitHub notifications to see them.",
                                                      "https://github.com/notifications")]
        for summary, body, url in events:
            self.notify_activity(summary, body, url)

    def notify_activity(self, summary, body, url):
        if not self.bus:
            return

        def sent(bus, result):
            try:
                number = bus.call_finish(result).unpack()[0]
            except GLib.Error:
                return
            self.note_urls[number] = url
            while len(self.note_urls) > 100:
                self.note_urls.pop(next(iter(self.note_urls)))

        self.bus.call("org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                      "org.freedesktop.Notifications", "Notify",
                      GLib.Variant("(susssasa{sv}i)", ("GitHub Accounts", 0, ICON, summary, body,
                                                       ["default", "Open"], {}, -1)),
                      GLib.VariantType("(u)"), Gio.DBusCallFlags.NONE, 2000, None, sent)

    def notification_signal(self, connection, sender, path, interface, signal, params):
        # Kept after a banner closes: the notification center can still open it later.
        if signal == "ActionInvoked" and params.unpack()[0] in self.note_urls:
            self.plugin.open(self.note_urls[params.unpack()[0]])

    def overview_render(self):
        if not self.widget:
            return
        login = self.active
        clear = dict(headline="", headline_icon="", caption="", rows=[], items=[], sections=[], footnote="")
        if not login:
            self.overview_urls = {}
            self.widget.update(**dict(clear, tint="graphite", caption="Sign in to GitHub in Settings → Accounts."))
            return
        tint, shown = self.tint(self.color(login)), self.overview
        data = shown["data"] if shown and shown["login"] == login else None
        if not data:
            busy = self.overview_busy == login or not shown
            caption = "Loading…" if busy and self.overview_wanted() else (shown or {}).get("error") or "Loading…"
            self.widget.update(**dict(clear, tint=tint, caption=caption, footnote=login))
            return
        reviews, mine, issues = data["reviews"], data["mine"], data["issues"]
        states = [pr["checks"] for pr in mine[1] if pr.get("checks")]
        failing = sum(s in ("FAILURE", "ERROR") for s in states)
        running = sum(s in ("PENDING", "EXPECTED") for s in states)
        if failing:
            checks, checks_icon = f"{failing} failing", "stillo-github-failed-symbolic"
        elif running:
            checks, checks_icon = "Running", "stillo-github-running-symbolic"
        elif states:
            checks, checks_icon = "Passing", "stillo-github-check-symbolic"
        else:
            checks, checks_icon = "None", "stillo-github-check-symbolic"
        unread = data["unread"]
        word = {"FAILURE": "Checks failing", "ERROR": "Checks failing", "PENDING": "Checks running",
                "EXPECTED": "Checks running", "SUCCESS": "Checks passed"}
        order = {"FAILURE": 0, "ERROR": 0, "PENDING": 1, "EXPECTED": 1}
        rows = [stillo.Row("Pull requests", mine[0], icon="stillo-github-pull-request-symbolic", id="row-pulls"),
                stillo.Row("Issues", issues[0], icon="stillo-github-issue-symbolic", id="row-issues"),
                stillo.Row("Unread", f"{unread}+" if data.get("unread_more") else unread, icon="stillo-github-bell-symbolic",
                           id="row-unread"),
                stillo.Row("Checks", checks, icon=checks_icon, id="row-checks")]
        # Checks opens the checks of the pull request most in need: failing first, then running.
        worst = next((pr for pr in sorted(mine[1], key=lambda pr: order.get(pr.get("checks"), 2))
                      if pr.get("checks") in order), None)
        row_urls = {"row-pulls": "https://github.com/pulls", "row-issues": "https://github.com/issues/assigned",
                    "row-unread": "https://github.com/notifications",
                    "row-checks": worst["url"] + "/checks" if worst else "https://github.com/pulls"}

        def where(node):
            return f'{node["repository"]["nameWithOwner"].rsplit("/", 1)[-1]} #{node["number"]}'

        mine_sorted = sorted(mine[1], key=lambda pr: order.get(pr.get("checks"), 2))
        groups = [("Review requests", reviews[0], [(pr, where(pr)) for pr in reviews[1]]),
                  ("Your pull requests", mine[0],
                   [(pr, ("Draft" if pr.get("isDraft") else word.get(pr.get("checks"), "Open")) + f" · {where(pr)}")
                    for pr in mine_sorted]),
                  ("Assigned issues", issues[0], [(issue, where(issue)) for issue in issues[1]])]
        self.overview_urls, sections = dict(row_urls), []
        for g, (title, count, entries) in enumerate(groups):
            items = []
            for i, (node, detail) in enumerate(entries[:6]):
                self.overview_urls[f"{g}-{i}"] = node["url"]
                items.append(stillo.Item(f"{g}-{i}", node["title"], detail))
            sections.append(stillo.Section(title, items, badge=str(count) if count else ""))
        footnote = login if not shown.get("error") else f"Offline · {shown['time']}"
        self.widget.update(tint=tint, headline=str(reviews[0]), headline_icon="stillo-github-review-symbolic",
                           caption="Review request" if reviews[0] == 1 else "Review requests",
                           rows=rows, items=[], sections=sections, footnote=footnote)

    def widget_clicked(self, item):
        if not self.active:
            self.open_settings()
        elif item in self.overview_urls:
            self.plugin.open(self.overview_urls[item])
        else:
            self.plugin.open("https://github.com/pulls/review-requested")
            self.overview_refresh(force=True)

    def widget_settings_changed(self, settings, key):
        if key in ("placement", "show-widgets"):
            self.overview_refresh()

    # ---- D-Bus --------------------------------------------------------------------------------
    def call(self, connection, sender, path, interface, method, params, invocation):
        args = params.unpack()
        error = None
        if method == "GetColors":
            colors = {login: self.color(login) for login in self.logins}
            invocation.return_value(GLib.Variant("(a{ss})", (colors,)))
            return
        if method == "GetAccounts":
            rows = [(login, *self.profile(login), login == self.active) for login in self.logins]
            invocation.return_value(GLib.Variant("(a(ssssb))", (rows,)))
            return
        if method == "GetBrowserSwitch":
            invocation.return_value(GLib.Variant("(b)", (self.browser_switch,)))
            return
        if method == "GetManaged":
            invocation.return_value(GLib.Variant("(b)", (self.managed,)))
            return
        if method == "SigningKeys":
            invocation.return_value(GLib.Variant("(a(ss))", (self.signing_keys(),)))
            return
        if method == "GetSigningKeys":
            keys = {login: self.signing_key(login) for login in self.logins}
            invocation.return_value(GLib.Variant("(a{ss})", (keys,)))
            return
        if method == "SshKeys":
            invocation.return_value(GLib.Variant("(as)", (self.ssh_keys(),)))
            return
        if method == "GetLogin":
            invocation.return_value(GLib.Variant("(bss)", self.login_state()))
            return
        if method == "CancelLogin":
            self.cancel_login()
        elif method == "SetBrowserSwitch":
            self.plugin.settings.set("browser-switch", bool(args[0]))
            self.sync_extension()
            self.changed()
        elif method == "SetManaged":
            self.set_managed(args[0])
        elif method == "Switch":
            error = self.switch(args[0])
        elif method == "Update":
            self.update(*args)
        elif method == "Add":
            error = self.add()
        elif method == "Remove":
            error = self.remove(args[0])
        elif method == "SetSigningKey":
            error = self.set_signing_key(*args)
        elif method == "SetColor":
            error = self.set_color(*args)
        else:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", method)
            return
        if error:
            invocation.return_dbus_error("org.stillo.GitHubAccounts1.Error.Failed", error)
        else:
            invocation.return_value(None)

    def start(self):
        self.plugin = stillo.Plugin(PLUGIN_ID)
        self.bus = self.plugin.bus
        info = Gio.DBusNodeInfo.new_for_xml(NODE)
        self.bus.register_object("/org/stillo/GitHubAccounts", info.interfaces[0], self.call, None, None)
        self.indicator = self.plugin.indicator(self.mark_file("#8E8E93"), title="GitHub", menu=self.menu_rows)
        os.makedirs(GH_DIR, exist_ok=True)
        self.monitor = Gio.File.new_for_path(GH_DIR).monitor_directory(Gio.FileMonitorFlags.WATCH_MOVES, None)
        self.monitor.connect("changed", self.hosts_changed)
        self.plugin.on_stop(self.cancel_login)
        self.plugin.on_settings_changed(self.settings_changed)
        self.widget = self.plugin.widget("overview", "GitHub", icon=ICON, size="extra-large",
                                         sizes=["large", "wide", "extra-large"], tint="graphite",
                                         on_activate=self.widget_clicked)
        source = Gio.SettingsSchemaSource.get_default()
        schema = source.lookup("org.stillo.desktop.widgets", True) if source else None
        if schema and schema.has_key("placement") and schema.has_key("show-widgets"):
            self.widget_settings = Gio.Settings.new("org.stillo.desktop.widgets")
            self.widget_settings.connect("changed", self.widget_settings_changed)
        self.bus.signal_subscribe("org.freedesktop.Notifications", "org.freedesktop.Notifications", None,
                                  "/org/freedesktop/Notifications", None, Gio.DBusSignalFlags.NONE,
                                  self.notification_signal)
        self.schedule()
        self.refresh()
        self.plugin.run()  # owns the plugin ID on the bus and serves until the desktop stops the plugin


if __name__ == "__main__":
    Accounts().start()
