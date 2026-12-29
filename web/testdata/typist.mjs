// SPDX-License-Identifier: GPL-2.0-only
// Plays a visitor who types, for TestTypingDelay, with the page's own code for measuring and a
// clock of its own. Prints the typing delay that the page would show, in milliseconds.
//
//   node typist.mjs NETWORK_MS KEY_INTERVAL_MS

import { Timing } from "../static/timing.js";

const [networkMs, intervalMs] = process.argv.slice(2).map(Number);
let now = 0;
performance.now = () => now;

const timing = new Timing(false);
const events = [];
for (let key = 0; key < 100; key++) {
  const at = 5_000 + key * intervalMs;
  events.push({ at, happens: () => timing.typed("x") });
  events.push({ at: at + networkMs, happens: () => timing.output().shown() });
}
for (const { at, happens } of events.toSorted((a, b) => a.at - b.at)) {
  now = at;
  happens();
}
console.log(timing.values().keyMs);
