// SPDX-License-Identifier: GPL-2.0-only
// The page: shows the terminal, and what state its session is in.

import { Session } from "./connection.js";
import { FitAddon } from "./xterm/addon-fit.mjs";
import { Terminal } from "./xterm/xterm.mjs";

const TIME_IS_SHORT = 120; // seconds

const page = Object.fromEntries(
  [...document.querySelectorAll("[id]")].map((element) => [element.id, element]),
);

const terminal = new Terminal({
  cursorBlink: true,
  fontFamily: 'ui-monospace, "Cascadia Mono", Menlo, Consolas, "DejaVu Sans Mono", monospace',
  fontSize: 14,
  scrollback: 5000,
  theme: {
    background: "#14171c",
    foreground: "#d7dce4",
    cursor: "#7fd88f",
    selectionBackground: "#3b4656",
    black: "#2c323c",
    red: "#e88388",
    green: "#7fd88f",
    yellow: "#e5c07b",
    blue: "#71aef2",
    magenta: "#c792ea",
    cyan: "#66c2cd",
    white: "#c5ccd6",
    brightBlack: "#6b7484",
    brightRed: "#f2a0a4",
    brightGreen: "#a1e6ad",
    brightYellow: "#f0d399",
    brightBlue: "#95c4f7",
    brightMagenta: "#d9b0f3",
    brightCyan: "#8ed6df",
    brightWhite: "#ffffff",
  },
});
const fit = new FitAddon();
const encoder = new TextEncoder();

let session = null;
let clock = 0;
let hasTyped = false;

function show(state) {
  page.status.dataset.state = state;
  page.status.textContent = state;
}

function typeKeys(bytes) {
  hasTyped = true;
  session?.type(bytes);
}

function size() {
  return { rows: terminal.rows, columns: terminal.cols };
}

function startClock(seconds) {
  const end = Date.now() + seconds * 1000;
  const update = () => {
    const left = Math.max(0, Math.round((end - Date.now()) / 1000));
    const minutes = Math.floor(left / 60);
    page.time.textContent = `${minutes}:${String(left % 60).padStart(2, "0")} left`;
    page.time.classList.toggle("short", left < TIME_IS_SHORT);
  };
  clearInterval(clock);
  clock = setInterval(update, 1000);
  update();
  page.time.hidden = false;
}

function finish(reason) {
  session = null;
  hasTyped = false;
  clearInterval(clock);
  page.time.hidden = true;
  show("ended");
  terminal.options.cursorBlink = false;
  page.reason.textContent = reason;
  page.notice.hidden = false;
  page.again.focus();
}

function readable(bytes) {
  const units = ["B", "KB", "MB", "GB"];
  let unit = 0;
  while (bytes >= 1000 && unit < units.length - 1) {
    bytes /= 1000;
    unit++;
  }
  return `${bytes.toFixed(unit === 0 || bytes >= 100 ? 0 : 1)} ${units[unit]}`;
}

function showPerformance(sample) {
  page.start.textContent = `${(sample.start_ms ?? 0).toFixed(0)} ms`;
  const cpu = sample.cpu_percent; // missing at first, because it needs two samples
  page.cpu.textContent = cpu === undefined ? "–" : `${Math.round(cpu)}%`;
  page.memory.textContent = readable(sample.memory_mib * 1024 * 1024);
  page.typed.textContent = readable(sample.terminal_in_bytes);
  page.printed.textContent = readable(sample.terminal_out_bytes);
}

// The server only measures while this is open.
function togglePerformance() {
  const isWanted = page.performance.hidden;
  page.performance.hidden = !isWanted;
  page.toggle.setAttribute("aria-expanded", String(isWanted));
  session?.watch(isWanted);
  terminal.focus();
}

function start() {
  session?.leave();
  page.notice.hidden = true;
  page.time.hidden = true;
  clearInterval(clock);
  hasTyped = false;
  show("starting");
  terminal.reset();
  terminal.options.cursorBlink = true;
  fit.fit();
  terminal.focus();

  const url = new URL("terminal", location.href);
  url.protocol = location.protocol === "https:" ? "wss:" : "ws:";
  session = new Session(url, size(), {
    output: (bytes, whenShown) => terminal.write(bytes, whenShown),
    running: (secondsLeft) => {
      show("running");
      startClock(secondsLeft);
    },
    lost: () => show("reconnecting"),
    sample: showPerformance,
    ended: finish,
  });
  session.watch(!page.performance.hidden);
}

terminal.loadAddon(fit);
terminal.open(page.terminal);
terminal.onData((text) => typeKeys(encoder.encode(text)));
terminal.onBinary((text) => typeKeys(Uint8Array.from(text, (byte) => byte.charCodeAt(0))));
terminal.onResize(() => session?.resize(size()));
terminal.attachCustomKeyEventHandler((event) => {
  // Ctrl-C belongs to the program in the terminal, so copying needs another key
  const isCopy = event.ctrlKey && event.shiftKey && event.code === "KeyC";
  if (isCopy && terminal.hasSelection()) {
    event.preventDefault();
    if (event.type === "keydown") {
      navigator.clipboard?.writeText(terminal.getSelection());
    }
    return false;
  }
  return true;
});
new ResizeObserver(() => fit.fit()).observe(page.terminal);
page.toggle.addEventListener("click", togglePerformance);
page.restart.addEventListener("click", start);
page.again.addEventListener("click", start);
// Some programs use Ctrl-W, which closes the tab in most browsers
window.addEventListener("beforeunload", (event) => {
  if (session && hasTyped) {
    event.preventDefault();
  }
});
window.addEventListener("pagehide", () => session?.leave());
window.addEventListener("pageshow", (event) => {
  if (event.persisted) {
    start(); // the browser kept the page, but its session has ended with pagehide
  }
});
window.addEventListener("online", () => session?.check());
document.addEventListener("visibilitychange", () => session?.check());

start();
