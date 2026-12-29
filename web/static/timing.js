// SPDX-License-Identifier: GPL-2.0-only
// Measures how fast this feels: the time until there is a prompt, and from a key press until it
// shows. latency.go explains the numbers.

const REMEMBERED_KEYS = 15;

// Output does not say which key it belongs to. So only a key after a pause is measured: by then,
// the keys before it show. This is longer than keys take even through a slow network.
const PAUSE_MS = 1000;

export class Timing {
  #from; // when the visitor asked for this computer
  #documentMs = 0;
  #requestMs = 0;
  #originMs = 0;
  #openMs = 0;
  #pageMs = 0;
  #connectMs = 0;
  #readyMs = 0;
  #typedAt = -Infinity;
  #keyAt = 0; // of the measured key, until it shows
  #keys = [];

  // For the first computer of a page, the time starts with opening the page.
  constructor(isFirst) {
    this.#from = isFirst ? 0 : performance.now();
    if (isFirst) {
      const [navigation] = performance.getEntriesByType("navigation");
      const origin = navigation?.serverTiming?.find(({ name }) => name === "cfOrigin");
      this.#requestMs = navigation?.requestStart ?? 0;
      this.#documentMs = navigation?.responseEnd ?? 0;
      this.#originMs = origin?.duration ?? 0;
    }
  }

  #passed() {
    return performance.now() - this.#from;
  }

  pageIsReady() {
    this.#pageMs ||= this.#passed();
  }

  isOpen() {
    this.#openMs ||= this.#passed();
  }

  isConnected() {
    this.#connectMs ||= this.#passed();
  }

  // Only for keys that programs usually show at once.
  typed(text) {
    const now = performance.now();
    const isAfterPause = now - this.#typedAt > PAUSE_MS;
    this.#typedAt = now;
    if (isAfterPause && !this.#keyAt && /^[ -~]$/.test(text)) {
      this.#keyAt = now;
    }
  }

  // Call this when output has come, and shown() of the result when the terminal has shown it.
  output() {
    const keyAt = this.#keyAt;
    this.#keyAt = 0;
    return {
      shown: () => {
        this.#readyMs ||= this.#passed();
        if (keyAt) {
          this.#keys.push(performance.now() - keyAt);
          this.#keys.splice(0, this.#keys.length - REMEMBERED_KEYS);
        }
      },
    };
  }

  // The names are those of browserTiming in latency.go.
  values() {
    const sorted = this.#keys.toSorted((a, b) => a - b);
    const keyMs = sorted[Math.floor(sorted.length / 2)] ?? 0;
    return {
      requestMs: this.#requestMs,
      originMs: this.#originMs,
      documentMs: this.#documentMs,
      pageMs: this.#pageMs,
      openMs: this.#openMs,
      connectMs: this.#connectMs,
      readyMs: this.#readyMs,
      keyMs,
    };
  }
}
