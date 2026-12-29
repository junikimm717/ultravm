// SPDX-License-Identifier: GPL-2.0-only
// The browser's side of a session. connection.go describes the protocol.
//
// The network can fail at any time, also without any sign of it. This notices, connects again, and
// continues exactly where it stopped. The page only sees the events in `on`.

const MAX_MESSAGE = 16 * 1024; // the server refuses much longer ones
const MAX_UNTAKEN = 256 * 1024; // sent, but not taken by the program yet
const REPORT_SHOWN_EVERY = 32 * 1024;
const SILENT_HEARTBEATS = 2.5; // after this many without a message, the connection is dead
const CONNECT_LIMIT = 10_000; // ms
const QUICK_START_LIMIT = 3000; // ms
const RETRY_DELAYS = [0, 500, 1000, 2000, 4000]; // ms; then always the last one

export class Session {
  #url;
  #on;
  #socket = null;
  #token = "";
  #size;
  #isWatching = false;
  #isOver = false;
  #quickStart; // a promise

  #received = 0; // bytes of output
  #shown = 0;
  #reportedShown = 0;

  #input = []; // what could still get lost, in pieces
  #forgotten = 0; // bytes of input before that
  #taken = 0; // bytes of input that the program has taken
  #sentPieces = 0; // of #input, in this connection
  #sentBytes = 0;

  #silence = 0; // timer
  #silenceLimit = CONNECT_LIMIT;
  #lastSign = 0; // when the server last sent something
  #retry = 0; // timer
  #attempts = 0;
  #lostAt = 0;
  #grace = 30_000; // ms. The server says how long it really is

  // on.output(bytes, whenShown), on.open() for every connection, on.running(secondsLeft),
  // on.lost(), on.sample(sample), on.ended(message), and on.timing(), which returns what the page
  // has measured
  constructor(url, size, on) {
    this.#url = url;
    this.#size = size;
    this.#on = on;
    this.#quickStart = this.#startQuickly();
    this.#connect();
  }

  type(bytes) {
    for (let start = 0; start < bytes.length; start += MAX_MESSAGE) {
      this.#input.push(bytes.slice(start, start + MAX_MESSAGE));
    }
    this.#sendInput();
  }

  // The address and headers for a request about this session, or null while it has not started.
  request(path, query = {}) {
    if (!this.#token || this.#isOver) {
      return null;
    }
    const url = this.#httpUrl(path);
    url.search = new URLSearchParams(query);
    return { url, token: this.#token, headers: { "X-Session": this.#token } };
  }

  resize(size) {
    this.#size = size;
    this.#send({ type: "resize", ...size });
  }

  watch(isWatching) {
    this.#isWatching = isWatching;
    this.#send({ type: "performance", wanted: isWatching });
  }

  // The visitor does not want this session any more.
  leave() {
    this.#send({ type: "leave" });
    if (this.#token) {
      // Arrives even if the page is being closed, or the connection is broken
      navigator.sendBeacon(this.#httpUrl("leave"), this.#token);
    }
    this.#finish();
  }

  // Call this when the network or the computer may just have come back.
  check() {
    if (this.#isOver) {
      return;
    }
    if (this.#retry) {
      this.#connect();
    } else if (Date.now() - this.#lastSign > this.#silenceLimit) {
      this.#lose();
    }
  }

  #httpUrl(name) {
    return new URL(name, this.#url.replace(/^ws/, "http"));
  }

  // An ordinary request is faster than opening a WebSocket. quickstart.go explains this. If it
  // fails, there is no token, and the WebSocket starts the session.
  async #startQuickly() {
    let answer;
    try {
      const response = await fetch(this.#httpUrl("session"), {
        method: "POST",
        body: JSON.stringify(this.#size),
        signal: AbortSignal.timeout(QUICK_START_LIMIT),
      });
      answer = await response.json();
    } catch {
      return;
    }
    if (this.#isOver) {
      if (answer.session) {
        navigator.sendBeacon(this.#httpUrl("leave"), answer.session);
      }
    } else if (answer.type === "ended") {
      this.#handleMessage(answer);
    } else {
      this.#token = answer.session;
      this.#on.running(answer.seconds);
      if (answer.output) {
        this.#receiveOutput(Uint8Array.from(atob(answer.output), (byte) => byte.charCodeAt(0)));
      }
    }
  }

  #isReady() {
    return this.#token !== "" && this.#socket?.isGreeted;
  }

  #send(message) {
    if (this.#isReady() && this.#socket.readyState === WebSocket.OPEN) {
      this.#socket.send(JSON.stringify(message));
    }
  }

  #connect() {
    clearTimeout(this.#retry);
    this.#retry = 0;
    const socket = new WebSocket(this.#url);
    socket.binaryType = "arraybuffer";
    this.#socket = socket;
    this.#silenceLimit = CONNECT_LIMIT;
    this.#noteSign();
    socket.onopen = async () => {
      this.#on.open();
      await this.#quickStart;
      if (socket !== this.#socket) {
        return;
      }
      const hello = { type: "hello", session: this.#token, bytes: this.#received };
      socket.send(JSON.stringify({ ...hello, ...this.#size }));
    };
    socket.onmessage = ({ data }) => {
      if (socket === this.#socket) {
        this.#noteSign();
        this.#handle(data);
      }
    };
    socket.onclose = () => {
      if (socket === this.#socket) {
        this.#lose();
      }
    };
  }

  #noteSign() {
    this.#lastSign = Date.now();
    clearTimeout(this.#silence);
    this.#silence = setTimeout(() => this.#lose(), this.#silenceLimit);
  }

  #lose() {
    const socket = this.#socket;
    this.#socket = null; // so that nothing from it counts any more
    socket?.close();
    clearTimeout(this.#silence);
    if (this.#isOver) {
      return;
    }
    if (!this.#lostAt) {
      this.#lostAt = Date.now();
      this.#on.lost();
    }
    // The server may notice the loss later than we do, so try a little longer than it waits
    if (Date.now() - this.#lostAt > this.#grace + 2 * CONNECT_LIMIT) {
      this.#finish();
      this.#on.ended("The connection was lost, and could not be restored.");
      return;
    }
    const delay = RETRY_DELAYS[Math.min(this.#attempts++, RETRY_DELAYS.length - 1)];
    this.#retry = setTimeout(() => this.#connect(), delay);
  }

  #finish() {
    this.#isOver = true;
    clearTimeout(this.#retry);
    clearTimeout(this.#silence);
    const socket = this.#socket;
    this.#socket = null;
    socket?.close();
  }

  #handle(data) {
    if (data instanceof ArrayBuffer) {
      this.#receiveOutput(new Uint8Array(data));
      return;
    }
    this.#handleMessage(JSON.parse(data));
  }

  #handleMessage(message) {
    switch (message.type) {
      case "started":
        this.#start(message);
        break;
      case "alive":
        this.#taken = message.taken;
        this.#forgetInput(message.taken);
        this.#sendInput();
        break;
      case "measure":
        this.#send({ type: "timing", ...this.#on.timing() });
        break;
      case "performance":
        this.#on.sample(message.sample);
        break;
      case "ended":
        this.#finish();
        this.#on.ended(message.message);
        break;
    }
  }

  #start(message) {
    this.#socket.isGreeted = true;
    this.#token = message.session;
    this.#grace = message.grace_s * 1000;
    this.#silenceLimit = message.heartbeat_s * SILENT_HEARTBEATS * 1000;
    this.#noteSign();
    this.#attempts = 0;
    this.#lostAt = 0;
    // The server says what arrived of our input. The rest got lost and is sent again.
    this.#taken = message.taken;
    this.#forgetInput(message.arrived);
    this.#sentPieces = 0;
    this.#sentBytes = 0;
    this.#reportedShown = 0;
    this.#sendInput();
    this.#reportShown();
    this.resize(this.#size); // it can have changed since the hello
    if (this.#isWatching) {
      this.watch(true);
    }
    this.#on.running(message.seconds);
  }

  #receiveOutput(bytes) {
    this.#received += bytes.length;
    this.#on.output(bytes, () => {
      this.#shown += bytes.length;
      if (this.#shown - this.#reportedShown >= REPORT_SHOWN_EVERY) {
        this.#reportShown();
      }
    });
  }

  #reportShown() {
    if (this.#isReady()) {
      this.#reportedShown = this.#shown;
      this.#send({ type: "shown", bytes: this.#shown });
    }
  }

  // Everything up to this position is safe in the server.
  #forgetInput(position) {
    while (this.#input.length > 0 && this.#forgotten < position) {
      const piece = this.#input[0];
      const known = Math.min(position - this.#forgotten, piece.length);
      this.#forgotten += known;
      this.#sentBytes = Math.max(0, this.#sentBytes - known);
      if (known < piece.length) {
        this.#input[0] = piece.slice(known);
        return;
      }
      this.#input.shift();
      this.#sentPieces = Math.max(0, this.#sentPieces - 1);
    }
  }

  #sendInput() {
    if (!this.#isReady() || this.#socket.readyState !== WebSocket.OPEN) {
      return;
    }
    while (
      this.#sentPieces < this.#input.length &&
      this.#forgotten + this.#sentBytes - this.#taken < MAX_UNTAKEN
    ) {
      const piece = this.#input[this.#sentPieces++];
      this.#sentBytes += piece.length;
      this.#socket.send(piece);
    }
  }
}
