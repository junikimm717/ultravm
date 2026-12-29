// SPDX-License-Identifier: GPL-2.0-only
// The panel with the files of the VM.

import { Queue, droppedFiles, uploadFile } from "./uploads.js";

const REFRESH_AFTER = 500; // ms after the terminal has printed something
const SVG = "http://www.w3.org/2000/svg";

function icon(name) {
  const svg = document.createElementNS(SVG, "svg");
  const use = document.createElementNS(SVG, "use");
  use.setAttribute("href", `#${name}`);
  svg.append(use);
  return svg;
}

function element(tag, properties = {}, ...children) {
  const created = Object.assign(document.createElement(tag), properties);
  created.append(...children);
  return created;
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

function join(folder, name) {
  return folder === "/" ? `/${name}` : `${folder}/${name}`;
}

function parent(folder) {
  return folder.replace(/\/[^/]*$/, "") || "/";
}

export class Files {
  #page;
  #session = () => null;
  #folder = ""; // empty: where the terminal is
  #entries = [];
  #uploads = new Queue();
  #refreshTimer = 0;
  #listings = 0; // so that a late answer does not replace a newer one

  constructor(page) {
    this.#page = page;
    page.up.addEventListener("click", () => this.#open(parent(this.#folder)));
    page.here.addEventListener("click", () => this.#open(""));
    page.upload.addEventListener("click", () => page.picker.click());
    page.picker.addEventListener("change", () => {
      this.#upload([...page.picker.files].map((file) => ({ file, path: file.name })));
      page.picker.value = "";
    });
    page.downloadAll.addEventListener("click", () => this.#download(this.#folder));
    page.download.addEventListener("load", () => this.#showDownloadProblem());
    this.#acceptDrops();
  }

  get isBusy() {
    return !this.#uploads.isEmpty;
  }

  // For a new VM.
  reset(session) {
    this.#session = () => session;
    this.#folder = "";
    this.#entries = [];
    this.#page.entries.replaceChildren();
    this.#page.transfers.replaceChildren();
    this.#page.path.textContent = "";
  }

  toggle(isOpen) {
    this.#page.files.hidden = !isOpen;
    this.#page.filesToggle.setAttribute("aria-expanded", String(isOpen));
    if (isOpen) {
      this.refresh();
    }
  }

  // Whatever the terminal prints can mean that files have changed.
  terminalPrinted() {
    if (!this.#page.files.hidden && !this.#refreshTimer) {
      this.#refreshTimer = setTimeout(() => {
        this.#refreshTimer = 0;
        this.refresh();
      }, REFRESH_AFTER);
    }
  }

  refresh() {
    return this.#list(this.#folder);
  }

  async #open(folder) {
    await this.#list(folder);
    this.#page.entries.scrollTop = 0;
  }

  async #list(folder) {
    const request = this.#session()?.request("files/list", { path: folder });
    if (!request || this.#page.files.hidden) {
      return;
    }
    const number = ++this.#listings;
    let response, body;
    try {
      response = await fetch(request.url, { headers: request.headers });
      body = await (response.ok ? response.json() : response.text());
    } catch {
      return; // the connection is gone. The next refresh will tell
    }
    if (number !== this.#listings) {
      return;
    }
    if (response.ok) {
      this.#show(body);
    } else if (folder && folder === this.#folder) {
      this.#open(""); // it was deleted
    } else {
      this.#report(body);
    }
  }

  #show({ path, entries, cut_off: isCutOff }) {
    const isSame =
      path === this.#folder && JSON.stringify(entries) === JSON.stringify(this.#entries);
    this.#folder = path;
    this.#page.path.textContent = path;
    this.#page.up.disabled = path === "/";
    this.#page.downloadAll.disabled = path === "/";
    if (isSame) {
      return; // keeps the focus and what is selected
    }
    this.#entries = entries;
    const rows = entries.map((entry) => this.#row(entry));
    if (isCutOff) {
      rows.push(element("li", { className: "hint", textContent: "… and more" }));
    }
    if (rows.length === 0) {
      rows.push(element("li", { className: "hint", textContent: "This folder is empty." }));
    }
    this.#page.entries.replaceChildren(...rows);
  }

  #row({ name, folder: isFolder, size }) {
    const path = join(this.#folder, name);
    const main = element(
      "button",
      { type: "button", className: "name", title: isFolder ? `Open ${name}` : `Download ${name}` },
      icon(isFolder ? "folderIcon" : "fileIcon"),
      element("span", { textContent: name }),
    );
    main.addEventListener("click", () => (isFolder ? this.#open(path) : this.#download(path)));
    const row = element("li", { className: isFolder ? "folder" : "file" }, main);
    if (!isFolder) {
      row.append(element("span", { className: "size", textContent: readable(size) }));
    }
    const title = isFolder ? `Download ${name} as .tar.gz` : `Download ${name}`;
    const properties = { type: "button", title, ariaLabel: title };
    const button = element("button", properties, icon("downloadIcon"));
    button.addEventListener("click", () => this.#download(path));
    row.append(button);
    return row;
  }

  #report(problem) {
    const row = element("li", { className: "failed", textContent: problem });
    this.#page.transfers.append(row);
    row.scrollIntoView();
    setTimeout(() => row.remove(), 15_000);
  }

  // ---- downloads

  // With a form, the browser streams the file to the disk by itself. The token is not part of the
  // address, so that it does not end up in a history.
  #download(path) {
    const request = this.#session()?.request("files/download");
    if (!request) {
      return;
    }
    const form = element("form", { method: "post", action: request.url, target: "download" });
    for (const [name, value] of Object.entries({ session: request.token, path })) {
      form.append(element("input", { type: "hidden", name, value }));
    }
    document.body.append(form);
    form.submit();
    form.remove();
  }

  // A download does not load anything into the frame, only an error message does.
  #showDownloadProblem() {
    const problem = this.#page.download.contentDocument?.body?.textContent.trim();
    if (problem) {
      this.#report(problem);
    }
  }

  // ---- uploads

  #upload(files) {
    const existing = new Set(this.#entries.map(({ name }) => name));
    const replaced = files.filter(({ path }) => existing.has(path)).map(({ path }) => path);
    if (replaced.length > 0 && !confirm(`Replace ${replaced.join(", ")}?`)) {
      return;
    }
    const session = this.#session();
    const folder = this.#folder;
    for (const { file, path } of files) {
      const bar = element("progress", { max: Math.max(file.size, 1), value: 0 });
      const row = element("li", { textContent: path }, bar);
      this.#page.transfers.append(row);
      this.#uploads.add(async () => {
        try {
          await uploadFile(
            (address, query) => session.request(address, query),
            file,
            join(folder, path),
            (sent) => {
              bar.value = sent;
            },
          );
          row.remove();
        } catch (error) {
          row.remove();
          this.#report(`${path}: ${error.message}`);
        }
        this.refresh();
      });
    }
  }

  #acceptDrops() {
    const hasFiles = (event) => event.dataTransfer?.types.includes("Files");
    window.addEventListener("dragover", (event) => {
      if (hasFiles(event)) {
        event.preventDefault();
        this.#page.dropHint.hidden = false;
      }
    });
    window.addEventListener("dragleave", (event) => {
      if (!event.relatedTarget) {
        this.#page.dropHint.hidden = true;
      }
    });
    window.addEventListener("drop", async (event) => {
      if (!hasFiles(event)) {
        return;
      }
      event.preventDefault();
      this.#page.dropHint.hidden = true;
      const files = droppedFiles(event.dataTransfer);
      this.toggle(true);
      if (!this.#folder) {
        await this.refresh(); // to know where the terminal is
      }
      this.#upload(await files);
    });
  }
}
