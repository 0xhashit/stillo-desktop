// Runs in the github.com page itself (the "main world"), because GitHub's menu and the requests it sends
// live there. On a "stillo-github-switch" event it switches to the account through GitHub's own switcher,
// exactly as a click would: the avatar menu, its ⇄ "Switch account" button, then the account in the list.
// GitHub then sends POST /switch_account itself. Nothing here reads or writes cookies.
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
    return [...document.querySelectorAll(CLICKABLE)]
      .find((b) => visible(b) && /^switch account/i.test((b.getAttribute("aria-label") || b.textContent || "").trim()));
  }

  // The account in the switch list: the smallest clickable element that names exactly this login.
  function accountEntry(login) {
    const wanted = login.toLowerCase();
    const words = (text) => text.toLowerCase().split(/[^a-z0-9-]+/);
    const candidates = [...document.querySelectorAll(CLICKABLE + ", li, form")]
      .filter((e) => visible(e) && words(label(e)).includes(wanted) && !/sign out|add account/i.test(label(e)))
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
    const avatar = await waitFor(avatarButton);
    if (!avatar) return { ok: false, reason: "no-menu" };
    avatar.click();
    const switcher = await waitFor(switchButton);
    if (!switcher) {
      closeMenus();
      return { ok: false, reason: "no-switcher" };
    }
    switcher.click();
    const entry = await waitFor(() => accountEntry(login));
    if (!entry) {
      closeMenus();
      return { ok: false, reason: "not-added" };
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
      result = { ok: false, reason: "error" };
    }
    document.dispatchEvent(new CustomEvent("stillo-github-switched", { detail: JSON.stringify(result) }));
  });
})();
