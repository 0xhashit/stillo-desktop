// Runs on github.com pages. Says which account the page is signed in as, and when the desktop has switched
// to another account, has page.js (which runs in the page, where
// GitHub's menu and its requests live) use GitHub's own account switcher. No cookies are touched.
"use strict";

(() => {
  if (window.top !== window || window.__stilloGithubContent) return;
  window.__stilloGithubContent = true;
  let busy = false;

  function currentLogin() {
    const meta = document.querySelector('meta[name="user-login"]');
    return meta ? meta.content : "";
  }

  async function switchTo(login) {
    if (busy || !login) return;
    if (login === currentLogin()) {
      await chrome.runtime.sendMessage({ type: "result", login, ok: true, reason: "already" });
      return;
    }
    busy = true;
    const result = await new Promise((resolve) => {
      const timer = setTimeout(() => resolve({ ok: false, reason: "timeout" }), 20000);
      document.addEventListener("stillo-github-switched", function done(event) {
        document.removeEventListener("stillo-github-switched", done);
        clearTimeout(timer);
        try {
          resolve(JSON.parse(event.detail));
        } catch (error) {
          resolve({ ok: false, reason: "page" });
        }
      });
      document.dispatchEvent(new CustomEvent("stillo-github-switch", { detail: JSON.stringify({ login }) }));
    });
    busy = false;
    await chrome.runtime.sendMessage({ type: "result", login, ok: result.ok, reason: result.reason, detail: result.detail || "" });
    if (result.ok && result.reason !== "sso") location.reload();
  }

  chrome.runtime.onMessage.addListener((message, sender, reply) => {
    if (message && message.type === "switch") switchTo(message.login);
    reply({});
  });

  chrome.runtime.sendMessage({ type: "hello", login: currentLogin() }).then((answer) => {
    if (answer && answer.switchTo) switchTo(answer.switchTo);
  }, () => {});
})();
