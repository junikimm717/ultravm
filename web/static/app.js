// SPDX-License-Identifier: GPL-2.0-only
// The page: shows the terminal, and what state its session is in.

import { Session } from "./connection.js";
import { Files } from "./files.js";
import { Timing } from "./timing.js";

const TIME_IS_SHORT = 120; // seconds

const page = Object.fromEntries(
  [...document.querySelectorAll("[id]")].map((element) => [element.id, element]),
);

const encoder = new TextEncoder();
const files = new Files(page);
const WIDE = 1000; // pixels: enough for the files next to the terminal

let terminal = null; // while its code still loads
let waiting = []; // output that came before that
let session = null;
let timing = null;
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
  if (terminal) {
    return { rows: terminal.rows, columns: terminal.cols };
  }
  // Close to what it will be. The VM hears about the difference later.
  const { clientWidth, clientHeight } = page.terminal;
  const rows = Math.floor(clientHeight / 19) || 24;
  return { rows, columns: Math.floor(clientWidth / 8.5) || 80 };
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
  if (terminal) {
    terminal.options.cursorBlink = false;
  }
  page.reason.textContent = reason;
  page.notice.hidden = false;
  page.again.focus();
}

function duration(ms) {
  if (!ms) {
    return "–";
  }
  return ms < 1000 ? `${Math.max(1, Math.round(ms))} ms` : `${(ms / 1000).toFixed(1)} s`;
}

function showPerformance(sample) {
  page.key.textContent = duration(sample.key_ms);
  page.network.textContent = duration(sample.network_ms);
  page.vm.textContent = duration(sample.vm_ms);
  page.ready.textContent = duration(sample.ready_ms);
  page.start.textContent = duration(sample.start_ms);
  const cpu = sample.cpu_percent; // missing at first, because it needs two samples
  page.cpu.textContent = cpu === undefined ? "–" : `${Math.round(cpu)}%`;
  page.memory.textContent = `${Math.round(sample.memory_mib)} MB`;
}

// The server only measures while this is open.
function togglePerformance() {
  const isWanted = page.performance.hidden;
  page.performance.hidden = !isWanted;
  page.toggle.setAttribute("aria-expanded", String(isWanted));
  session?.watch(isWanted);
  terminal?.focus();
}

function print(bytes, whenShown) {
  if (terminal) {
    terminal.write(bytes, whenShown);
  } else {
    waiting.push([bytes, whenShown]);
  }
}

function start() {
  session?.leave();
  page.notice.hidden = true;
  page.time.hidden = true;
  clearInterval(clock);
  hasTyped = false;
  waiting = [];
  show("starting");
  if (terminal) {
    terminal.reset();
    terminal.options.cursorBlink = true;
    terminal.focus();
  }

  const current = new Timing(timing === null);
  timing = current;
  if (terminal) {
    current.pageIsReady();
  }
  const url = new URL("terminal", location.href);
  url.protocol = location.protocol === "https:" ? "wss:" : "ws:";
  session = new Session(url.href, size(), {
    output: (bytes, whenShown) => {
      const { shown } = current.output();
      files.terminalPrinted();
      print(bytes, () => {
        shown();
        whenShown();
      });
    },
    open: () => current.isOpen(),
    timing: () => current.values(),
    running: (secondsLeft) => {
      current.isConnected();
      show("running");
      startClock(secondsLeft);
    },
    lost: () => show("reconnecting"),
    sample: showPerformance,
    ended: finish,
  });
  files.reset(session);
  session.watch(!page.performance.hidden);
}

async function loadTerminal() {
  const { createTerminal } = await import("./terminal.js");
  terminal = createTerminal(page.terminal, {
    text: (text) => {
      timing.typed(text);
      typeKeys(encoder.encode(text));
    },
    bytes: typeKeys,
    resized: () => session?.resize(size()),
  });
  timing.pageIsReady();
  session?.resize(size());
  for (const [bytes, whenShown] of waiting) {
    terminal.write(bytes, whenShown);
  }
  waiting = [];
  terminal.focus();
}

page.toggle.addEventListener("click", togglePerformance);
page.filesToggle.addEventListener("click", () => files.toggle(page.files.hidden));
page.restart.addEventListener("click", start);
page.again.addEventListener("click", start);
// Some programs use Ctrl-W, which closes the tab in most browsers
window.addEventListener("beforeunload", (event) => {
  if (session && (hasTyped || files.isBusy)) {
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

files.toggle(window.innerWidth >= WIDE);
start();
loadTerminal().catch((error) => {
  console.error(error);
  session?.leave();
  finish("This page could not be loaded completely. Please reload it.");
});
