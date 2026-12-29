# Web terminal

For people who want to give others a Linux computer in the browser. `fvm-web` serves a page with a terminal. Every visitor
gets a VM of their own, with editors, languages, tools and games in it. It is thrown away when they leave or reload the page. If
only the connection breaks, the VM waits for them, and the page reconnects by itself.

## Run it

`fvm-web` is one file that depends on nothing but the programs of `fvm`. The release contains both:

    tar xf fvm-0.1.0-x86_64.tar.zst
    fvm-0.1.0-x86_64/lib/fvm-web                       # then open http://127.0.0.1:8080

The first start prepares the `playground` image. That downloads packages, needs `passt`, and takes a minute or more. To avoid
it on a server, export the image elsewhere (`fvm image export playground playground.fvmimg`) and put the file into the
unpacked release: it is then imported instead.

After `install.sh`, the command is just `fvm-web`. You can also copy that one file anywhere, and say where the rest is:

    fvm-web -vm-dir ~/Downloads/fvm-0.1.0-x86_64       # or set FVM_DIR

Without `-vm-dir` it looks in its own directory, in an unpacked release next to it, in `~/.local` and in your `PATH`.

The most useful options (`fvm-web -h` lists all):

| Option | Meaning |
|---|---|
| `-listen 127.0.0.1:8080` | Where to serve |
| `-time-limit 30m`, `-idle-limit 10m` | When a VM ends: at the latest, and without a key press |
| `-reconnect-limit 2m` | How long a VM waits for a visitor whose connection broke. It counts as in use until then |
| `-max-vms N` | VMs at once. By default as many as fit into 70% of the free memory, if each uses all it may |
| `-max-vms-per-visitor 3` | VMs at once for one address |
| `-disk 512` | MiB that a VM may write to its disk, which is kept in memory |
| `-image NAME` | Another image than `playground` |
| `-network user` | Internet access for visitors. Off by default |

If you have set [limits for all your VMs](many-vms.md#limits), those of visitors count as well. A visitor for whom there is no
place within a second is told to try again later.

## Files

Next to the terminal is a panel with the files of the VM. It opens by itself if the window is wide enough.

- **Import:** drag files or folders onto the page, or use "Upload files". They go into the folder that the panel shows. Large
  files are sent in parts, and a part is sent again if the connection breaks. A file only gets its name once it is complete;
  until then it ends in `.uploading`
- **Export:** a click on a file downloads it. Folders come as a `.tar.gz` archive
- **Limit:** everything has to fit into what a VM may write to its disk (`-disk`)

Files go straight from the browser into the VM and back. The server does not store them. When the VM ends, they are gone, so
visitors have to download what they want to keep. As always, files from a VM that ran untrusted code are untrusted.

This works with every image that has a shell, `tar`, and the usual GNU tools (`find`, `stat`, `truncate`).

## Put it on the internet

The server has no login and no encryption, and by default only listens on this computer. Put a proxy in front of it that
does both, such as Cloudflare. Then:

- **Keep `-listen` on `127.0.0.1`** and connect the proxy from there, for example with `cloudflared`. Otherwise people can go
  around it.
- **Add `-client-header CF-Connecting-IP`.** Without it all visitors seem to come from the proxy, and share the limit for one.
  Only use it behind a proxy that always sets this header, because visitors could otherwise make it up.
- **Think twice about `-network user`.** Everything visitors do on the internet then comes from your address.

What protects your computer from the visitors is described in [Security](security.md), with its limits. CPU time is only
limited by the size of a VM (2 processors) and a low priority. Whoever runs the server can see everything visitors type, and their files.

## When something breaks

| What | What happens |
|---|---|
| The connection breaks | The page shows "reconnecting" and tries again. The VM goes on, and nothing typed or printed gets lost |
| The network goes silent, without an error | Server and page both notice within 25 seconds, and then it is the same |
| The visitor does not come back | The VM ends after the reconnect limit |
| The visitor's computer sleeps for longer than that | The VM is gone, and the page says so |
| A program prints faster than the browser can show | It has to wait, as in any terminal |
| The server is stopped or restarted | All VMs end. The page says so |
| The server crashes or is killed | All VMs end as well. The page notices when the server is back |

## See how the VMs perform

Visitors see the figures of their own VM at the top of the page, and can close them with "Performance". To see all of them, on the server:

    fvm-web watch

This shows a table that is always up to date. First comes what visitors experience:

| | Total | Parts |
|---|---|---|
| Typing delay | From a key press until it shows on the visitor's screen. The middle one of the last 15 measured keys. Only the first key after a pause of a second is measured, because output does not say which key it belongs to | The network to the visitor and back, and the VM |
| Ready after | From opening the page until there is a prompt | When the page had arrived ("document"), when its terminal was loaded ("page"), when the server had answered ("connect"), and how long the VM took to start. The middle two happen at the same time, so these do not add up. The prompt comes with an ordinary request, often before the connection for typing is open. Keys pressed until then are kept |

Then come broken connections, CPU, memory and output. The first line sums up the load times of the last 100 VMs. The totals
are measured by the visitor's browser, so a visitor could send wrong ones about their own VM. The time to log in at a proxy is
not included.

It rings the terminal's bell when something is slow or looks suspicious:

- typing is slow for a visitor (300 ms) for 10 seconds, and whether the network or the VM is to blame
- a VM took longer than 5 seconds until it was ready
- a VM keeps a processor busy for a minute, above all if nobody is typing. That is what mining looks like, but also a long
  build
- it uses more than 80% of its memory, or floods the terminal with more than 5 MiB/s for 10 seconds
- more than 20 VMs start within a minute
- a VM crashes, or a page sends messages that ours never would
- the server itself ends or hangs. The watcher then keeps trying to connect again

If the output is not a terminal, it prints only these alerts, one per line. So you can pass them on:

    fvm-web watch | while read -r alert; do notify-send "$alert"; done

It judges from the outside, by how much is used. It cannot see what somebody does, and does not measure network traffic.
There are only alerts while it is running.

The figures come from a TCP port, `127.0.0.1:8081` by default, that sends one JSON object per line. Any program can read it,
for example `nc 127.0.0.1 8081`. Whoever can connect can read it, so keep it internal. `-telemetry ""` turns it off. The
server measures a VM only while such a program is connected or its visitor has the figures open, which they are at first. It never stores them.

## Work on it

    make web-dev          # runs from the source. Changes to the page show after a reload
    make test-web         # also tests with real VMs
    make web              # builds build/fvm-web

This needs Go 1.24 or newer, and the tests also Node.js 22 or newer. `make web-dev` finds the programs in `build/` by itself. `web/static/xterm/` and `web/vendor/`
contain the code of others ([xterm.js](https://xtermjs.org), [websocket](https://github.com/coder/websocket)), unchanged except
for a reference to a debugging file in the former.
