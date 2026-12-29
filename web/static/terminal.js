// SPDX-License-Identifier: GPL-2.0-only
// The terminal on the page: how it looks, and how it reacts to keys and a changed size. This is
// where the big library is needed, so app.js loads it while it already connects.

import { FitAddon } from "./xterm/addon-fit.mjs";
import { Terminal } from "./xterm/xterm.mjs";

const OPTIONS = {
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
};

// Ctrl-C belongs to the program in the terminal, so copying needs another key.
function handleCopying(terminal, event) {
  const isCopy = event.ctrlKey && event.shiftKey && event.code === "KeyC";
  if (!isCopy || !terminal.hasSelection()) {
    return true;
  }
  event.preventDefault();
  if (event.type === "keydown") {
    navigator.clipboard?.writeText(terminal.getSelection());
  }
  return false;
}

// on.text(text) and on.bytes(bytes) are for keys, on.resized() for a new size.
export function createTerminal(element, on) {
  const terminal = new Terminal(OPTIONS);
  const fit = new FitAddon();
  terminal.loadAddon(fit);
  terminal.open(element);
  terminal.attachCustomKeyEventHandler((event) => handleCopying(terminal, event));
  fit.fit();
  terminal.onData(on.text);
  terminal.onBinary((text) => on.bytes(Uint8Array.from(text, (byte) => byte.charCodeAt(0))));
  terminal.onResize(on.resized);
  new ResizeObserver(() => fit.fit()).observe(element);
  return terminal;
}
