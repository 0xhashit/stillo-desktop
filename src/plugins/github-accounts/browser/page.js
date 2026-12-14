// Runs in the github.com page itself (the "main world"), because GitHub's menu and the requests it sends
// live there. On a "stillo-github-switch" event it switches to the account the way GitHub's own account
// switcher does: POST /switch_account with the account's user_session_id and from=nav_panel, taking the id
// from the account list GitHub's avatar menu loads (/_side-panels/user.json). When that list can't be had,
// it clicks through GitHub's menu instead: the avatar, its ⇄ "Account switcher" button, then the account. Nothing here reads or writes
// cookies.
(() => {
  "use strict";
  if (window.__stilloGithubSwitch) return;
  window.__stilloGithubSwitch = true;

  const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

  // GitHub's own switch request, watched (not changed) so we know when it has answered.
  let answered = null;
  const fetch0 = window.fetch;
  window.fetch = function (input, init) {
    const promise = fetch0.apply(this, arguments);
    try {
      const url = new URL(typeof input === "string" ? input : input.url, location.href);
      if (url.origin === location.origin && url.pathname === "/switch_account" && answered) {
        const report = answered;
        promise.then((response) => response.clone().json().then(
          (body) => report(response.ok && body && body.success !== false),
          () => report(response.ok)), () => report(false));
      }
    } catch (error) {
      // never get in the way of GitHub's own requests
    }
    return promise;
  };

  function visible(element) {
    if (!element || !element.isConnected) return false;
    const box = element.getBoundingClientRect();
    return box.width > 0 && box.height > 0 && getComputedStyle(element).visibility !== "hidden";
  }

  function label(element) {
    return [element.getAttribute("aria-label"), element.getAttribute("title"), element.textContent]
      .filter(Boolean).join(" ").replace(/\s+/g, " ").trim();
  }

  async function waitFor(find, timeout = 6000) {
    const deadline = Date.now() + timeout;
    while (Date.now() < deadline) {
      const found = find();
      if (found) return found;
      await sleep(100);
    }
    return null;
  }

  const CLICKABLE = "button, a[href], [role='menuitem'], [role='menuitemradio'], [role='option'], [role='button']";

  function avatarButton() {
    const known = document.querySelector("button[aria-label='Open user navigation menu'], " +
      "button[aria-label='Open user account menu'], [data-target='deferred-side-panel.panelTrigger']");
    if (visible(known)) return known;
    return [...document.querySelectorAll("header button, header summary, header [role='button']")]
      .find((b) => visible(b) && /user (navigation|account) menu|view profile and more/i.test(label(b)));
  }

  function switchButton() {
    const known = document.querySelector("[data-telemetry-action='global.user_menu.open_account_switcher']");
    if (visible(known)) return known;
    return [...document.querySelectorAll(CLICKABLE)].find((b) => visible(b) &&
      /^(account switcher|switch account)/i.test((b.getAttribute("aria-label") || b.textContent || "").trim()));
  }

  // The headers GitHub's own requests carry (its verifiedFetch): without the fetch nonce and client version
  // GitHub turns the request down.
  function githubHeaders(extra) {
    const meta = (name) => (document.querySelector(`meta[name="${name}"]`) || {}).content || "";
    const headers = { "X-Requested-With": "XMLHttpRequest", ...extra };
    if (meta("fetch-nonce")) headers["X-Fetch-Nonce"] = meta("fetch-nonce");
    if (meta("release")) headers["X-GitHub-Client-Version"] = meta("release");
    return headers;
  }

  // GitHub's own list of the accounts signed in on this browser, from the request its avatar menu makes
  // (/_side-panels/user.json): [{login, userSessionId, ...}]. Falls back to a list embedded in the page.
  async function accountList() {
    try {
      const response = await fetch0.call(window, "/_side-panels/user.json",
        { credentials: "include", headers: githubHeaders({ Accept: "application/json" }) });
      if (response.ok) {
        const body = await response.json();
        if (body && Array.isArray(body.stashedAccounts)) {
          return { accounts: body.stashedAccounts, path: body.switchAccountPath, source: "side-panel" };
        }
      }
    } catch (error) {
      // not available; try the page
    }
    let found = null;
    const visit = (value) => {
      if (found || !value || typeof value !== "object") return;
      if (Array.isArray(value.stashedAccounts)) {
        found = { accounts: value.stashedAccounts, path: value.switchAccountPath, source: "page" };
        return;
      }
      for (const key of Object.keys(value)) visit(value[key]);
    };
    for (const script of document.querySelectorAll("script[type='application/json']")) {
      if (!script.textContent.includes("stashedAccounts")) continue;
      try {
        visit(JSON.parse(script.textContent));
      } catch (error) {
        // not JSON we understand
      }
      if (found) return found;
    }
    return null;
  }

  async function post(path, id) {
    const form = new FormData();
    form.append("user_session_id", String(id));
    form.append("from", "nav_panel");
    const response = await fetch0.call(window, new URL(path || "/switch_account", location.origin), {
      method: "POST", body: form, credentials: "same-origin",
      headers: githubHeaders({ Accept: "application/json", "GitHub-Verified-Fetch": "true" }),
    });
    let body = null;
    try {
      body = await response.json();
    } catch (error) {
      // not JSON
    }
    if (response.ok && body && body.success) return { ok: true };
    if (body && body.reason === "emu_sso_redirect" && body.redirect_to) {
      location.href = body.redirect_to;
      return { ok: true, reason: "sso" };
    }
    const said = body && (body.error || body.reason);
    return { ok: false, reason: "refused", detail: `HTTP ${response.status}${said ? `: ${said}` : ""}` };
  }

  // Whether one of the element's own text pieces is exactly the login. GitHub writes the login and the name
  // side by side ("octocat" then "The Octocat"), so the joined text has no space between them.
  function namesLogin(element, wanted) {
    const walker = document.createTreeWalker(element, NodeFilter.SHOW_TEXT);
    for (let node = walker.nextNode(); node; node = walker.nextNode()) {
      if (node.nodeValue.trim().toLowerCase() === wanted) return true;
    }
    return (element.getAttribute("aria-label") || "").toLowerCase().split(/[^a-z0-9-]+/).includes(wanted);
  }

  // The account in the switch list: the smallest clickable element that names exactly this login.
  function accountEntry(login) {
    const wanted = login.toLowerCase();
    const candidates = [...document.querySelectorAll(CLICKABLE + ", li, form")]
      .filter((e) => visible(e) && namesLogin(e, wanted) && !/sign out|add account/i.test(label(e)))
      .filter((e) => !e.closest("header") || e.closest("[role='dialog'], dialog, [aria-modal='true'], [role='menu'], [role='listbox']"));
    candidates.sort((a, b) => label(a).length - label(b).length);
    for (const entry of candidates) {
      const target = entry.matches(CLICKABLE) ? entry : entry.querySelector("button, [type='submit'], a[href]") || entry;
      if (visible(target)) return target;
    }
    return null;
  }

  function closeMenus() {
    document.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }));
  }

  async function switchTo(login) {
    const meta = document.querySelector('meta[name="user-login"]');
    if (!meta || !meta.content) return { ok: false, reason: "signed-out" };
    if (meta.content === login) return { ok: true, reason: "already" };
    const list = await accountList();
    let seen = "";
    if (list) {
      const account = list.accounts.find((a) => a && String(a.login).toLowerCase() === login.toLowerCase());
      seen = `${list.source} lists ${list.accounts.map((a) => a && a.login).filter(Boolean).join(", ") || "no accounts"}`;
      if (account && (typeof account.userSessionId === "number" || account.userSessionId)) {
        return post(list.path, account.userSessionId);
      }
      // Listed without a session: GitHub signed it out on this browser and its menu would open the sign-in page.
      if (account) return { ok: false, reason: "expired" };
      // Not in that list: let GitHub's own menu have the last word.
    }
    const avatar = await waitFor(avatarButton);
    if (!avatar) return { ok: false, reason: "no-menu", detail: seen };
    avatar.click();
    const switcher = await waitFor(switchButton);
    if (!switcher) {
      closeMenus();
      return { ok: false, reason: "no-switcher", detail: seen };
    }
    switcher.click();
    const entry = await waitFor(() => accountEntry(login));
    if (!entry) {
      const shown = [...document.querySelectorAll("[data-telemetry-action='global.user_menu.switch_account'], " +
        "[role='menu'] [role='menuitem']")].filter(visible).map((e) => label(e)).slice(0, 6).join(" | ");
      closeMenus();
      return { ok: false, reason: "not-added", detail: `${seen ? seen + "; " : ""}menu shows ${shown || "nothing"}` };
    }
    const result = new Promise((resolve) => {
      answered = resolve;
      setTimeout(() => resolve(null), 10000);
    });
    entry.click();
    const ok = await result;
    answered = null;
    if (ok === null) {
      // No request seen: GitHub may have switched with a form post instead, which reloads the page.
      return { ok: false, reason: "no-answer" };
    }
    return ok ? { ok: true } : { ok: false, reason: "refused" };
  }

  document.addEventListener("stillo-github-switch", async (event) => {
    let result;
    try {
      result = await switchTo(JSON.parse(event.detail).login);
    } catch (error) {
      result = { ok: false, reason: "error", detail: String(error && error.message || error) };
    }
    document.dispatchEvent(new CustomEvent("stillo-github-switched", { detail: JSON.stringify(result) }));
  });
})();
