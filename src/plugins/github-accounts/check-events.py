#!/usr/bin/env python3
"""Check the GitHub searches, repository filters and activity notifications of GitHub Accounts as plain
functions: which searches Settings asks for, what the widget counts, and which changes between two checks
become notifications. Needs no network, bus or gh."""
import importlib.util
import json
import os
import sys

PLUGIN = os.path.abspath(sys.argv[1])
sys.path.insert(0, os.path.join(os.path.dirname(PLUGIN), "..", "sdk"))
try:
    spec = importlib.util.spec_from_file_location("github_accounts", PLUGIN)
    gh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gh)
except ImportError as error:
    print(f"skipping: {error}")
    sys.exit(77)

failures = []


def expect(what, value, wanted):
    if value == wanted:
        print(f"ok - {what}")
    else:
        print(f"not ok - {what}\n  got:    {value!r}\n  wanted: {wanted!r}")
        failures.append(what)


DEFAULTS = {"widget-reviews": "personal", "widget-pulls": "author", "widget-unread": "personal", "widget-repos": "",
            "notify-assigned": True, "notify-review-requested": True, "notify-team-reviews": False,
            "notify-comments-assigned": True, "notify-comments-mine": False, "notify-reviews": True,
            "notify-checks": True, "notify-merged": False, "notify-mentions": True, "notify-repos": ""}


def settings(**changes):
    return dict(DEFAULTS, **{k.replace("_", "-"): v for k, v in changes.items()})


# ---- Repository filters ----
expect("repository lists accept commas, spaces, owners and links",
       gh.repo_patterns("acme/app, octo/*  stillo https://github.com/Foo/Bar/ bad repo!"),
       ["acme/app", "octo/*", "stillo/*", "foo/bar", "bad/*"])
expect("they become search qualifiers", gh.repo_scope(["acme/app", "octo/*"]), " repo:acme/app user:octo")
expect("an empty list matches everything", gh.repo_matches([], "acme/app"), True)
expect("owner/* matches any repository of the owner", gh.repo_matches(["octo/*"], "Octo/Site"), True)
expect("other repositories do not match", gh.repo_matches(["octo/*", "acme/app"], "acme/lib"), False)

# ---- Searches ----
plan = gh.plan_searches("me", settings(), widget=True, events=False)
expect("by default the widget asks only for review requests to you",
       plan["reviews"][0], "is:open archived:false is:pr user-review-requested:me")
expect("and only for pull requests you opened", (plan["mine"][0], "assigned_pulls" in plan),
       ("is:open archived:false is:pr author:me", False))
plan = gh.plan_searches("me", settings(widget_reviews="teams", widget_pulls="assigned", widget_repos="acme/app, octo/*"),
                        widget=True, events=False)
expect("with teams it asks for every review request, scoped to the chosen repositories",
       plan["reviews"][0], "is:open archived:false is:pr review-requested:me repo:acme/app user:octo")
expect("pull requests assigned to you can be added",
       plan["assigned_pulls"][0], "is:open archived:false is:pr assignee:me -author:me repo:acme/app user:octo")
expect("a personal unread count then still knows the direct requests", "direct" in plan, True)
plan = gh.plan_searches("me", settings(), widget=False, events=True)
expect("notifications ask only for what is turned on, in every repository",
       sorted(plan), ["ev_assigned", "ev_direct", "ev_mine"])
expect("without the widget nothing is fetched for it", "reviews" in plan, False)
expect("merges and team reviews are asked for once turned on",
       sorted(gh.plan_searches("me", settings(notify_merged=True, notify_team_reviews=True), False, True)),
       ["ev_assigned", "ev_direct", "ev_merged", "ev_mine", "ev_team"])
query = gh.graphql_query(gh.plan_searches("me", settings(), True, True))
expect("one GraphQL query holds every search",
       (query.count("search(query:"), query.startswith("query($ev_assigned: String!, $ev_direct: String!")), (6, True))
expect("web addresses come from API addresses",
       (gh.web_url("https://api.github.com/repos/acme/app/pulls/7"), gh.web_url("https://api.github.com/repos/a/b/issues/3"),
        gh.web_url(None)),
       ("https://github.com/acme/app/pull/7", "https://github.com/a/b/issues/3", "https://github.com/notifications"))


# ---- What the widget counts ----
def pr(number, repo, title="Change", checks=None, comments=0, last=None, reviews=()):
    return {"title": title, "url": f"https://github.com/{repo}/pull/{number}", "number": number,
            "repository": {"nameWithOwner": repo},
            "commits": {"nodes": [{"commit": {"statusCheckRollup": {"state": checks} if checks else None}}]},
            "comments": {"totalCount": comments, "nodes": [last] if last else []},
            "latestReviews": {"nodes": [{"id": i, "state": s, "url": f"https://github.com/{repo}/pull/{number}#{i}",
                                         "author": {"login": a}} for i, s, a in reviews]}}


def issue(number, repo, title="Bug", comments=0, last=None):
    return {"title": title, "url": f"https://github.com/{repo}/issues/{number}", "number": number,
            "repository": {"nameWithOwner": repo}, "comments": {"totalCount": comments, "nodes": [last] if last else []}}


graphql = json.dumps({"data": {
    "reviews": {"issueCount": 2, "nodes": [pr(7, "acme/app"), pr(8, "octo/site")]},
    "mine": {"issueCount": 1, "nodes": [pr(1, "acme/app")]},
    "assigned_pulls": {"issueCount": 2, "nodes": [pr(1, "acme/app"), pr(4, "acme/lib")]},
    "issues": {"issueCount": 0, "nodes": []}}})
unread = json.dumps([
    {"id": "1", "reason": "review_requested", "subject": {"url": "https://api.github.com/repos/acme/app/pulls/7"},
     "repository": {"full_name": "acme/app"}},
    {"id": "2", "reason": "review_requested", "subject": {"url": "https://api.github.com/repos/acme/app/pulls/99"},
     "repository": {"full_name": "acme/app"}},
    {"id": "3", "reason": "team_mention", "repository": {"full_name": "acme/app"}},
    {"id": "4", "reason": "mention", "repository": {"full_name": "octo/site"}}])
data = gh.Accounts.overview_parse(graphql, unread, settings())
expect("the unread count leaves out team mentions and review requests to teams", data["unread"], 2)
expect("everything counts when teams are included", gh.Accounts.overview_parse(graphql, unread, settings(widget_unread="all"))["unread"], 4)
data = gh.Accounts.overview_parse(graphql, unread, settings(widget_repos="acme/*"))
expect("a repository filter also applies to answers GitHub did not scope",
       (data["reviews"][0], [n["number"] for n in data["reviews"][1]], data["unread"]), (1, [7], 1))
data = gh.Accounts.overview_parse(graphql, unread, settings(widget_pulls="assigned"))
expect("assigned pull requests join yours without doubles", [n["number"] for n in data["mine"][1]], [1, 4])

# ---- Notifications ----
comment = lambda who, text="Looks good": {"url": f"https://github.com/c/{who}", "bodyText": text, "author": {"login": who}}
before_data = {
    "ev_direct": {"nodes": [pr(7, "acme/app")]},
    "ev_assigned": {"nodes": [pr(5, "acme/app", "Assigned PR", comments=1, last=comment("ann")), issue(4, "acme/app")]},
    "ev_mine": {"nodes": [pr(1, "acme/app", "My PR", checks="SUCCESS", reviews=[("r1", "COMMENTED", "bob")]),
                          pr(2, "octo/site", "Other PR", checks="FAILURE")]}}
after_data = {
    "ev_direct": {"nodes": [pr(7, "acme/app"), pr(9, "acme/lib", "Please review")]},
    "ev_assigned": {"nodes": [pr(5, "acme/app", "Assigned PR", comments=3, last=comment("bob", "Can you   rebase?")),
                              issue(4, "acme/app"), issue(6, "octo/site", "New bug")]},
    "ev_mine": {"nodes": [pr(1, "acme/app", "My PR", checks="FAILURE",
                             reviews=[("r1", "COMMENTED", "bob"), ("r2", "APPROVED", "ann"), ("r3", "APPROVED", "me")]),
                          pr(2, "octo/site", "Other PR", checks="FAILURE", comments=1, last=comment("cat"))]}}
mention = {"id": "m1", "reason": "mention", "updated_at": "2026-12-16T10:00:00Z",
           "subject": {"title": "Docs", "url": "https://api.github.com/repos/octo/site/issues/12"},
           "repository": {"full_name": "octo/site"}}
before, after = gh.snapshot(before_data, []), gh.snapshot(after_data, [mention])
events = gh.find_events("me", before, after, settings())
expect("changes become notifications, each with the page a click opens", [(s, u) for s, b, u in events], [
    ("Review requested", "https://github.com/acme/lib/pull/9"),
    ("Issue assigned to you", "https://github.com/octo/site/issues/6"),
    ("bob commented", "https://github.com/c/bob"),
    ("ann approved your pull request", "https://github.com/acme/app/pull/1#r2"),
    ("Checks failed", "https://github.com/acme/app/pull/1/checks"),
    ("Mentioned in octo/site", "https://github.com/octo/site/issues/12")])
expect("a comment shows who wrote what", events[2][1], "Assigned PR\nCan you rebase?")
expect("the first check only remembers what is there", gh.find_events("me", {}, after, settings()), [])
expect("a repository filter keeps notifications to those repositories",
       [s for s, b, u in gh.find_events("me", before, after, settings(notify_repos="octo/*"))],
       ["Issue assigned to you", "Mentioned in octo/site"])
expect("turned-off notifications stay quiet",
       gh.find_events("me", before, after, {k: False if k.startswith("notify-") else v for k, v in settings().items()}), [])
events = gh.find_events("me", before, after, settings(notify_comments_mine=True))
expect("comments on your own pull requests can be turned on", "cat commented" in [s for s, b, u in events], True)
team_before = gh.snapshot({"ev_direct": {"nodes": []}, "ev_team": {"nodes": []}}, None)
team_after = gh.snapshot({"ev_direct": {"nodes": [pr(3, "a/b")]}, "ev_team": {"nodes": [pr(3, "a/b"), pr(4, "a/b")]}}, None)
expect("a team request is told apart from one to you",
       [(s, u) for s, b, u in gh.find_events("me", team_before, team_after, settings(notify_team_reviews=True))],
       [("Review requested", "https://github.com/a/b/pull/3"),
        ("Review requested from your team", "https://github.com/a/b/pull/4")])
expect("an unchanged mention does not notify twice",
       gh.find_events("me", gh.snapshot({}, [mention]), gh.snapshot({}, [mention]), settings()), [])
sys.exit(1 if failures else 0)
