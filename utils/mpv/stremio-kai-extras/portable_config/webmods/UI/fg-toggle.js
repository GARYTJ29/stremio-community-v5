/**
 * @name Frame Generation Toggle
 * @description Adds an "FG 1x/2x/3x" button to the player control bar (and a
 *              Ctrl+S shortcut) that cycles DLSS frame generation during playback
 * @version 1.0.0
 * @author stremio-community-v5
 *
 * Each press sends profile-manager's "cycle-fg" script-message
 * (1x -> 2x -> 3x -> 1x). The button never guesses its own state:
 * profile-manager publishes it to the "user-data/kai/fg" property ("1" | "2" |
 * "3" | "unavailable"), the shell forwards property changes to the WebView,
 * and this reads them back. So the label also stays right when the filter
 * gives up (unsupported GPU, software decoding) and FG drops back to 1x.
 *
 * The last choice is remembered in localStorage ("kai-fg-multiplier");
 * mpv-bridge.js sends it with the playback metadata so the next file starts
 * the same way.
 *
 * Hidden entirely unless stremio_fg.dll and NVIDIA's nvngx_dlssg.dll sit next
 * to stremio.exe (profile-manager checks, and publishes "unavailable").
 */

(function () {
  "use strict";

  if (window.top !== window) return;
  if (window.KaiFgToggle && window.KaiFgToggle.initialized) return;
  window.KaiFgToggle = { initialized: true };

  const PLAYER_ROUTE = "#/player";
  const FG_PROP = "user-data/kai/fg";
  const STORAGE_KEY = "kai-fg-multiplier";
  const BUTTON_ID = "kai-fg-toggle";
  const OBSERVE_DEBOUNCE_MS = 250;

  const CONTROL_BAR = '[class*="control-bar-container"]';
  const CONTROL_BUTTONS = '[class*="control-bar-buttons-container"]';
  const MENU_LAYER = '[class*="menu-layer"],[class*="side-drawer-layer"]';
  const PLAYER_CONTAINER = '[class*="player-container"]';

  // "1" | "2" | "3" | "unavailable"
  let fgState = "unavailable";
  let button = null;
  let observer = null;
  let observerTimer = null;
  let propObserved = false;

  // ── shell transport ──────────────────────────────────────────────────────

  function shell(event, args) {
    try {
      if (!window.chrome || !window.chrome.webview) return;
      window.chrome.webview.postMessage(
        JSON.stringify({
          type: 6,
          object: "transport",
          method: "handleInboundJSON",
          args: [event, args || []],
        }),
      );
    } catch (e) {
      /* shell not attached */
    }
  }

  function cycleFg() {
    if (fgState === "unavailable") return;
    shell("mpv-command", ["script-message-to", "profile_manager", "cycle-fg"]);
  }

  // Asked for once per page load: the shell re-registers the observer with mpv on
  // every call, so repeating it would duplicate every property change.
  function observeFgProp() {
    if (propObserved) return;
    propObserved = true;
    shell("mpv-observe-prop", [FG_PROP]);
  }

  function onShellMessage(event) {
    let msg = event && event.data;
    if (typeof msg === "string") {
      try {
        msg = JSON.parse(msg);
      } catch (e) {
        return;
      }
    }
    if (!msg || !Array.isArray(msg.args)) return;
    if (msg.args[0] !== "mpv-prop-change") return;

    const change = msg.args[1];
    if (!change || change.name !== FG_PROP) return;
    setState(typeof change.data === "string" ? change.data : "unavailable");
  }

  // ── button ───────────────────────────────────────────────────────────────

  function setState(next) {
    if (next !== "1" && next !== "2" && next !== "3") next = "unavailable";
    const userVisibleChange = next !== "unavailable" && fgState !== "unavailable";
    fgState = next;
    // Remember only changes made while FG was usable: a file that can't run FG
    // (or the reset between files) must not wipe the user's choice.
    if (userVisibleChange) {
      try {
        localStorage.setItem(STORAGE_KEY, next);
      } catch (e) {
        /* storage unavailable */
      }
    }
    applyState();
  }

  function applyState() {
    if (!button) return;
    button.dataset.fg = fgState;
    const on = fgState === "2" || fgState === "3";
    button.setAttribute("aria-pressed", on ? "true" : "false");
    const label = button.querySelector(".kai-fg-label");
    if (label) label.textContent = "FG " + (fgState === "unavailable" ? "1" : fgState) + "x";
    button.title = on
      ? "DLSS frame generation: " + fgState + "x (Ctrl+S to cycle)"
      : "DLSS frame generation: off (Ctrl+S to cycle)";
  }

  function createButton() {
    const el = document.createElement("div");
    el.id = BUTTON_ID;
    // "button-container" in the class name is deliberate: gamepad.cpp walks the
    // control bar with [class*="button-container"], so naming it this way is what
    // puts the toggle in reach of the d-pad alongside the real controls.
    el.className = "kai-fg-toggle button-container-kai-fg";
    el.tabIndex = -1;
    el.setAttribute("role", "button");
    el.setAttribute("aria-label", "Cycle DLSS frame generation");
    el.innerHTML =
      '<svg viewBox="0 0 24 24" aria-hidden="true" focusable="false">' +
      '<path d="M13.2 2 4 13.4h5.9L8.8 22 18 10.6h-5.9z"/></svg>' +
      '<span class="kai-fg-label">FG 1x</span>';

    el.addEventListener("click", (e) => {
      e.preventDefault();
      e.stopPropagation();
      cycleFg();
    });
    // The web UI's own Buttons blur on mousedown and the player container turns a
    // mousedown into "close every menu"; neither should happen from this one.
    el.addEventListener("mousedown", (e) => e.stopPropagation());
    el.addEventListener("keydown", (e) => {
      if (e.key !== "Enter" && e.key !== " " && e.code !== "Space") return;
      e.preventDefault();
      e.stopPropagation();
      cycleFg();
    });

    return el;
  }

  function mount() {
    const bar = document.querySelector(CONTROL_BAR);
    if (!bar) return false;
    const row = bar.querySelector(CONTROL_BUTTONS) || bar;

    if (!button) button = createButton();
    if (button.parentNode !== row) row.appendChild(button);
    applyState();
    return true;
  }

  function unmount() {
    if (button && button.parentNode) button.parentNode.removeChild(button);
  }

  // ── keyboard shortcut ────────────────────────────────────────────────────

  // The web UI maps a bare "S" to the subtitles menu. Its handler sits on window
  // too and does not check for modifiers, so this runs in the capture phase and
  // stops the event outright rather than letting Ctrl+S reach it.
  function onKeyDown(e) {
    if (!e.ctrlKey || e.altKey || e.metaKey) return;

    // Ctrl+O: frame-rate overlay (scripts/fps-overlay.lua). Works whether or
    // not FG is available, so plain playback can be checked too.
    if ((e.code === "KeyO" || String(e.key).toLowerCase() === "o") && isPlayerRoute()) {
      const t = e.target;
      if (t && (t.tagName === "INPUT" || t.tagName === "TEXTAREA" || t.isContentEditable)) return;
      e.preventDefault();
      e.stopImmediatePropagation();
      shell("mpv-command", ["script-message-to", "fps_overlay", "toggle-fps-overlay"]);
      return;
    }

    if (e.code !== "KeyS" && String(e.key).toLowerCase() !== "s") return;
    if (!isPlayerRoute() || fgState === "unavailable") return;

    const target = e.target;
    if (target) {
      const tag = target.tagName;
      if (tag === "INPUT" || tag === "TEXTAREA" || target.isContentEditable) {
        return;
      }
    }

    e.preventDefault();
    e.stopImmediatePropagation();

    // If the UI got the keypress first anyway, its subtitles menu is now open
    // over the video. Close it the way the UI does - Escape would also navigate
    // back a page.
    const menuWasOpen = !!document.querySelector(MENU_LAYER);
    cycleFg();
    if (!menuWasOpen) setTimeout(closeStrayMenu, 0);
  }

  function closeStrayMenu() {
    if (!document.querySelector(MENU_LAYER)) return;
    const container = document.querySelector(PLAYER_CONTAINER);
    if (!container) return;
    container.dispatchEvent(
      new MouseEvent("mousedown", {
        bubbles: true,
        cancelable: true,
        view: window,
      }),
    );
  }

  // ── lifecycle ────────────────────────────────────────────────────────────

  function isPlayerRoute() {
    return window.location.hash.startsWith(PLAYER_ROUTE);
  }

  // React rebuilds the control bar as the overlay comes and goes, which drops the
  // button out of the DOM; re-mounting on mutation is what keeps it there.
  function startObserver() {
    if (observer) return;
    observer = new MutationObserver(() => {
      if (observerTimer) return;
      observerTimer = setTimeout(() => {
        observerTimer = null;
        const el = document.getElementById(BUTTON_ID);
        if (!el || !el.isConnected) mount();
      }, OBSERVE_DEBOUNCE_MS);
    });
    observer.observe(document.body, { childList: true, subtree: true });
  }

  function stopObserver() {
    if (observerTimer) {
      clearTimeout(observerTimer);
      observerTimer = null;
    }
    if (observer) {
      observer.disconnect();
      observer = null;
    }
  }

  function checkRoute() {
    if (isPlayerRoute()) {
      observeFgProp();
      mount();
      startObserver();
    } else {
      stopObserver();
      unmount();
    }
  }

  function start() {
    window.addEventListener("keydown", onKeyDown, true);
    window.addEventListener("hashchange", () => setTimeout(checkRoute, 250));
    if (window.chrome && window.chrome.webview) {
      window.chrome.webview.addEventListener("message", onShellMessage);
    }
    checkRoute();
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", start);
  } else {
    start();
  }
})();
