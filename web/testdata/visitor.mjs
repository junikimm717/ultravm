// SPDX-License-Identifier: GPL-2.0-only
// Plays a visitor with the page's own code for the connection, for TestBadNetwork: pastes a long
// text while the VM prints another one, and says at the end whether both arrived unchanged.
//
//   node visitor.mjs URL

import { createHash } from "node:crypto";

import { Session } from "../static/connection.js";

const NUMBERS = 1_000_000;
const encoder = new TextEncoder();
const text = Array.from({ length: 700_000 }, (_, i) => `${i} `).join("");
const md5 = createHash("md5").update(text).digest("hex");
let screen = "";
let losses = 0;

const session = new Session(process.argv[2], { rows: 24, columns: 80 }, {
  output(bytes, whenShown) {
    screen += Buffer.from(bytes).toString("latin1");
    setTimeout(whenShown, 1); // like a terminal, which needs some time
  },
  open() {},
  running() {},
  lost() {
    losses++;
  },
  sample() {},
  ended(message) {
    console.log(JSON.stringify({ problem: `ended: ${message}`, losses }));
    process.exit();
  },
});

async function seen(pattern) {
  for (;;) {
    const match = screen.match(pattern);
    if (match) {
      return match;
    }
    await new Promise((resolve) => setTimeout(resolve, 20));
  }
}

// The program sleeps first, so that input piles up in the server while connections come and go.
// The sum is printed last, so that it does not end up in the middle of a number.
const command =
  `stty raw -echo; echo REA""DY; seq 0 ${NUMBERS - 1} & ` +
  `sum=$(sleep 2; head -c ${text.length} | md5sum); wait; echo $sum; echo DO""NE\n`;
session.type(encoder.encode(command));
await seen(/READY/);
session.type(encoder.encode(text));
await seen(/DONE/);

const numbers = [...screen.matchAll(/^(\d+)\r*$/gm)].map((match) => Number(match[1]));
const isComplete = numbers.length === NUMBERS && numbers.every((number, i) => number === i);
const problems = [];
if (!isComplete) {
  problems.push(`${numbers.length} numbers arrived, or in the wrong order`);
}
if (!screen.includes(md5)) {
  problems.push("the VM received something else than what was typed");
}
console.log(JSON.stringify({ problem: problems.join("; "), losses }));
process.exit();
