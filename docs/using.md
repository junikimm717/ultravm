# Using fvm

For people who have installed `fvm` and want more than the examples in the [README](../README.md). `fvm COMMAND --help` lists every
option.

## One command

    fvm run -i ./project -w /work -t 60 dev -- make test
    fvm run -o /tmp/out=./result dev -- sh -c '...'

`-i` copies a directory in and `-o` copies one out at the end, even if the command failed. `-t` is a time limit in seconds. Every run
starts from the same state, and nothing comes back except what `-o` copies.

Input, output and the exit status pass through as if the command ran locally. Three exit statuses are special, although a command
can return them too:

| | |
|---|---|
| 123 | No place was free within the time given with `-W` (see [limits](many-vms.md#limits)) |
| 124 | The time limit was reached |
| 125 | The VM failed |

## A shell

Without a command, `fvm run dev` opens a shell in a new VM and `fvm exec job1` opens one in a VM that is already running. Colours,
editors, Ctrl-C and resizing the window work. Other programs that need a terminal want `-T`: `fvm run -T dev -- python3`.

At a terminal, `fvm` also prints how long the VM took to start: ⚡ is below 15 ms, 🚀 30, 🐇 100, 🚲 500, 🐢 2000, and 🐌 is slower.

## Tab completion

Tab completes commands, options, and the names of VMs, images, checkpoints and setups, in bash, zsh and fish. With `fvm cp job1:/etc/`, it
also completes files in the VM. File names with characters that mean something to a shell, such as spaces, are left out there, because the
VM decides what they are.

The installer puts it in place for `fvm` and `ultravm`. bash needs the package `bash-completion`, and a new shell. zsh does not look below
`~/.local`; the installer says which line to add to `~/.zshrc`.

## A VM that stays

    fvm start -n user dev job1
    fvm cp ./project job1:/work                       # copy a directory in
    fvm exec -w /work -t 120 job1 -- npm install
    fvm cp job1:/work ./result                        # and out again
    fvm stop job1                                     # throw it away

Files and background processes are kept until `fvm stop`. `fvm ls` lists these VMs. Commands do not wait for each other, so
several people or agents can work in one VM at the same time. Start servers in the background:
`sh -c 'server >/dev/null 2>&1 &'`.

### Copy files

`fvm cp FROM TO` works like `scp` and `cp -r`, for files and directories, while the VM is running:

    fvm cp notes.txt job1:/work/                      # into the VM
    fvm cp job1:/work/notes.txt .                     # out of it

- If the target is a directory that exists, the copy goes into it: a second `fvm cp ./project job1:/work` makes `/work/project`. To
  update the files in `/work` instead, copy the contents: `fvm cp ./project/. job1:/work`. It does not delete anything.
- On your computer, a directory from a VM always has to be a new one. The VM decides what is in it, and must not be able to overwrite
  your files.

### Reach a server in it

    fvm forward job1                                  # list the ports in use in the VM
    fvm forward job1 8080                             # until Ctrl-C, 127.0.0.1:8080 leads to it

This works at any time, for servers that only listen on `localhost`, and for VMs without a network. The VM cannot use it to reach
anything.

### Keep its disk

With `--keep`, a VM survives `fvm stop` and a restart of the computer:

    fvm start --keep dev box                          # its disk starts as a copy of the image
    fvm stop box                                      # programs get 10 s to end; the disk stays
    fvm start box                                     # go on with everything that is on it
    fvm rm box                                        # delete it for good

Running programs and files in `/tmp` are lost, but [services that start at boot](images.md#start-services-at-boot) come back.
Options such as `-n` are not remembered, so give them at each start.

The disk grows when the VM needs more, whatever `size` the image's recipe gives, and shrinks when the VM is stopped. It leaves
the last tenth of your disk free, or 10 GB of a big one. For untrusted code, set a limit at each start:
`fvm start -q 20000 box` allows 20000 MiB at most.

### Branch off from a running one

Say an agent has installed everything and built the project, and now wants to try two ways to fix a bug. `fvm fork` makes two more VMs
that go on from exactly there, with the same files, memory and running programs:

    fvm start dev work
    fvm exec work -- ./build-everything.sh
    fvm fork work fix-a fix-b
    fvm exec fix-a -- ...                             # nobody else notices what happens in here

The original goes on, and stands still for about a millisecond. A copy can be forked again, any number of times.

`fvm checkpoint` keeps such a point under a name, also after you have stopped the VM or restarted the computer. Use it like an image:

    fvm checkpoint work built
    fvm start built fix-c
    fvm run built -- ./test.sh
    fvm rm built

`fvm tree` shows what comes from what:

    dev  (image)
    └─ work  (running)
       ├─ built  (checkpoint, 5 minutes ago, 222 MB)
       │  └─ fix-c  (running)
       ├─ fix-a  (running)
       └─ fix-b  (running)

What to know about it:

- Programs in the background go on in the copies. A command that somebody runs with `fvm exec` at that moment ends there, and so do
  network connections.
- Copies made with `fvm fork` may do what the original may, such as reach the internet, unless you give other options. VMs started from a
  checkpoint get the options that you give, like those from an image.
- A checkpoint contains the memory of the VM, and with it all passwords and keys that programs were using.
- A checkpoint works until you update `fvm`, and only on this computer. To keep the files for longer, make an image with `fvm save`.
- VMs with a disk of their own (`--keep`) cannot be copied like this.

## Network

| Option | What the VM can reach |
|---|---|
| none | Nothing |
| `--allow pypi.org` | This server, on ports 80 and 443. Can be repeated |
| `--allow '*.example.com'` | Everything below `example.com` |
| `--allow github.com:22` | Another port |
| `-n user` | All public IPv4 addresses |

None of these gives access to your computer or its local network. With `--allow`, or with a [setup](setups.md), `fvm` lists the
servers that it blocked at the end, so you can run a program first and then decide what to allow. [Security](security.md#allowed-servers) says what an allowed server can still leak.

## Many VMs

If each VM runs one job, let [`ultravm`](swarms.md) start them. If you or your agents start many yourselves, set a limit once, so that
they do not use up your memory. Further VMs then wait in line:

    fvm limits vms=24 memory=20000                    # at most 24 VMs, which may use 20000 MiB in all
    fvm limits                                        # how much of that is taken

[How to choose the numbers](many-vms.md).
