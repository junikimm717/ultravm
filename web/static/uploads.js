// SPDX-License-Identifier: GPL-2.0-only
// Sends files to the VM: some at the same time, large ones in parts, and parts again if they fail.

const PART = 32 * 1024 * 1024; // bytes. files.go and Cloudflare refuse much larger requests
const AT_ONCE = 3;
const ATTEMPTS = 5;
const RETRY_DELAY = 2000; // ms

export class UploadError extends Error {}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// Resolves if the server has the part, and to an error message if it does not want it. Rejects if
// the connection failed. fetch() cannot tell how much has been sent, hence the old interface.
function sendPart(request, part, onProgress) {
  return new Promise((resolve, reject) => {
    const connection = new XMLHttpRequest();
    connection.open("POST", request.url);
    for (const [name, value] of Object.entries(request.headers)) {
      connection.setRequestHeader(name, value);
    }
    connection.upload.onprogress = ({ loaded }) => onProgress(loaded);
    connection.onload = () => {
      if (connection.status === 204) {
        resolve("");
      } else if (connection.status >= 502) {
        reject(new Error("the server cannot be reached"));
      } else {
        resolve(connection.responseText || `status ${connection.status}`);
      }
    };
    connection.onerror = () => reject(new Error("the connection was lost"));
    connection.send(part);
  });
}

async function sendPartWithRetries(createRequest, part, onProgress) {
  for (let attempt = 1; ; attempt++) {
    const request = createRequest();
    if (!request) {
      throw new UploadError("this computer is gone");
    }
    try {
      const problem = await sendPart(request, part, onProgress);
      if (problem) {
        throw new UploadError(problem);
      }
      return;
    } catch (error) {
      if (error instanceof UploadError || attempt === ATTEMPTS) {
        throw error;
      }
      await sleep(RETRY_DELAY);
    }
  }
}

// createRequest(path, query) makes the request, see Session.request().
export async function uploadFile(createRequest, file, path, onProgress) {
  let offset = 0;
  do {
    const part = file.slice(offset, offset + PART);
    const isLast = offset + part.size === file.size;
    const query = { path, offset, ...(isLast && { last: "" }) };
    const start = offset;
    await sendPartWithRetries(
      () => createRequest("files/upload", query),
      part,
      (sent) => onProgress(start + sent),
    );
    offset += part.size;
  } while (offset < file.size);
}

// Runs the tasks in order, a few at a time.
export class Queue {
  #waiting = [];
  #running = 0;

  add(task) {
    this.#waiting.push(task);
    this.#next();
  }

  get isEmpty() {
    return this.#running === 0;
  }

  async #next() {
    if (this.#running === AT_ONCE || this.#waiting.length === 0) {
      return;
    }
    this.#running++;
    await this.#waiting.shift()();
    this.#running--;
    this.#next();
  }
}

// What was dropped, as a list of { file, path }, with the files in folders. This has to be called
// during the event, because the browser forgets the items after that.
export async function droppedFiles(transfer) {
  const roots = [...transfer.items].map((item) => item.webkitGetAsEntry?.()).filter(Boolean);
  if (roots.length === 0) {
    return [...transfer.files].map((file) => ({ file, path: file.name }));
  }
  const found = [];
  const visit = async (entry) => {
    if (entry.isFile) {
      const file = await new Promise((resolve, reject) => entry.file(resolve, reject));
      found.push({ file, path: entry.fullPath.slice(1) });
      return;
    }
    const reader = entry.createReader();
    for (;;) {
      // Gives only some of them at a time
      const some = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
      if (some.length === 0) {
        return;
      }
      for (const child of some) {
        await visit(child);
      }
    }
  };
  for (const root of roots) {
    await visit(root);
  }
  return found;
}
