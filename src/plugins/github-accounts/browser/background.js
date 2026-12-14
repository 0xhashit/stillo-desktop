// Stillo GitHub Accounts, browser side. The Stillo plugin tells this extension, through a native messaging
// host, which GitHub account is active on the desktop. When that changes, the next github.com tab asks
// GitHub's own account switcher to change to the same account (content.js and page.js do that in the page).
// The extension never reads or writes cookies: GitHub's own switcher does the switching.
"use strict";

const HOST = "org.stillo.github_accounts";
let port = null;
let retry = 2000;

function connect() {
  try {
    port = chrome.runtime.connectNative(HOST);
  } catch (error) {
    port = null;
    schedule();
    return;
  }
  port.onMessage.addListener(fromHost);
  port.onDisconnect.addListener(() => {
    port = null; // the host is missing, or Stillo's plugin went away; try again later
    void chrome.runtime.lastError;
    schedule();
  });
}

function schedule() {
  setTimeout(connect, retry);
  retry = Math.min(retry * 2, 5 * 60 * 1000);
}

function toHost(message) {
  try {
    if (port) port.postMessage(message);
  } catch (error) {
    // the host has gone; it gets the next result
  }
}

// The desktop switched (or this is the first answer since the browser started): remember the account
// that github.com should switch to, unless the desktop has not changed since the last time.
async function fromHost(message) {
  retry = 2000;
  if (!message || typeof message.active !== "string" || !message.active) return;
  const { desktop } = await chrome.storage.local.get("desktop");
  if (message.active === desktop) return;
  await chrome.storage.local.set({ desktop: message.active, pending: message.active });
  await applyToOpenTab();
}

// One tab is enough: GitHub's account applies to the whole browser. Prefer the tab the user is looking at.
async function applyToOpenTab() {
  const { pending } = await chrome.storage.local.get("pending");
  if (!pending) return;
  const tabs = await chrome.tabs.query({ url: "https://github.com/*" });
  if (!tabs.length) return; // the next github.com page asks for it
  tabs.sort((a, b) => Number(b.active) - Number(a.active) || (b.lastAccessed || 0) - (a.lastAccessed || 0));
  for (const tab of tabs) {
    try {
      await chrome.tabs.sendMessage(tab.id, { type: "switch", login: pending });
      return;
    } catch (error) {
      // No content script there: the tab was open before the extension was installed or updated.
    }
    try {
      await chrome.scripting.executeScript({ target: { tabId: tab.id }, files: ["page.js"], world: "MAIN" });
      await chrome.scripting.executeScript({ target: { tabId: tab.id }, files: ["content.js"] });
      await chrome.tabs.sendMessage(tab.id, { type: "switch", login: pending });
      return;
    } catch (error) {
      // still loading or not reachable; try another tab
    }
  }
}

chrome.runtime.onMessage.addListener((message, sender, reply) => {
  (async () => {
    const { pending } = await chrome.storage.local.get("pending");
    if (message.type === "hello") {
      // A github.com page loaded, signed in as message.login.
      if (!pending || !message.login) return reply({});
      if (pending === message.login) {
        await chrome.storage.local.remove("pending");
        toHost({ type: "result", ok: true, login: pending });
        return reply({});
      }
      return reply({ switchTo: pending });
    }
    if (message.type === "result") {
      // One attempt per desktop switch, so a failing switch never repeats on every page.
      if (message.login === pending) await chrome.storage.local.remove("pending");
      toHost({ type: "result", ok: !!message.ok, login: message.login, reason: message.reason || "", detail: message.detail || "" });
      return reply({});
    }
    reply({});
  })();
  return true;
});

connect();
