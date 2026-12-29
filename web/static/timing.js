// SPDX-License-Identifier: GPL-2.0-only
// Measures how fast this feels: the time until there is a prompt, and from a key press until it
// shows. latency.go explains the numbers.

const REMEMBERED_KEYS = 15;

export class Timing {
  #from; // when the visitor asked for this computer
  #pageMs;
  #readyMs = 0;
  #keyAt = 0; // of a key that does not show yet
  #keys = [];

  // For the first computer of a page, the time starts with opening the page.
  constructor(isFirst) {
    this.#from = isFirst ? 0 : performance.now();
    this.#pageMs = isFirst ? performance.now() : 0;
  }

  // Only for keys that programs usually show at once.
  typed(text) {
    if (!this.#keyAt && /^[ -~]$/.test(text)) {
      this.#keyAt = performance.now();
    }
  }

  // Call this when output has come, and shown() of the result when the terminal has shown it.
  output() {
    const keyAt = this.#keyAt;
    this.#keyAt = 0;
    return {
      shown: () => {
        const now = performance.now();
        this.#readyMs ||= now - this.#from;
        if (keyAt) {
          this.#keys.push(now - keyAt);
          this.#keys.splice(0, this.#keys.length - REMEMBERED_KEYS);
        }
      },
    };
  }

  // The names are those of browserTiming in latency.go.
  values() {
    const sorted = this.#keys.toSorted((a, b) => a - b);
    const keyMs = sorted[Math.floor(sorted.length / 2)] ?? 0;
    return { pageMs: this.#pageMs, readyMs: this.#readyMs, keyMs };
  }
}
