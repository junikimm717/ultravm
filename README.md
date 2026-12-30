# fvm: throw-away Linux virtual machines in milliseconds

`fvm` runs commands in small virtual machines (VMs) that are ready in 5 to 10 ms and are thrown away afterwards. They are
this fast because they do not boot: each one continues from a saved, already running VM (a snapshot). It is made for running
code you do not trust, for example letting an AI model build and test a project without access to your files, your network
or your system.

    fvm run dev -- gcc --version                              # one command in a fresh VM
    fvm run -i ./project -w /work -t 60 dev -- make test      # with a copy of ./project in /work, for at most 60 s
    fvm run -o /tmp/out=./result dev -- sh -c '...'           # copies /tmp/out out of the VM at the end
    fvm run -n user dev -- curl -sI https://example.com       # with internet access; there is none by default
    fvm start dev job1                                        # a VM that stays, named job1
    fvm exec job1 -- uname -a                                 # run something in it, as often as you like
    fvm stop job1                                             # and throw it away
    fvm run dev                                               # a shell to use yourself, like docker run --rm -it

`dev` is the name of an image: a disk with Debian, compilers, Python and Node.js. There is also `playground`, for people: it
has editors, tools and games. `fvm-web` gives everybody who opens [a web page](docs/web.md) a terminal in such a VM.

## Install

You need:

- Linux on an x86-64 processor, and access to `/dev/kvm`, the kernel's interface for virtual machines. If you lack access,
  `sudo usermod -aG kvm $USER` and a new login usually help
- On Ubuntu, a permission for the sandbox: `install.sh` prints the commands. [Why](docs/security.md#the-sandbox)
- [`passt`](https://passt.top), new enough that `passt --help` lists `--dns-host`, for internet access and for building images
- `python3`, `zstd` and the ext4 tools (`e2fsprogs`), for managing images

From a release archive, into `~/.local` and without root:

    tar xf fvm-0.1.0-x86_64.tar.zst
    fvm-0.1.0-x86_64/install.sh

Or [from source](docs/building.md): `make all swarm && make install` (`swarm` builds `ultravm`, and needs Go). To install somewhere else, for example for all users of the computer:

    sudo fvm-0.1.0-x86_64/install.sh --prefix=/usr/local

`--help` shows the other options. To uninstall, add `--uninstall` to the same command. This keeps your images, which are in
`~/.local/share/fvm`. Each user has their own.

Then get an image. Either build one of those that are included, in the directory you unpacked. This downloads Debian packages
and takes a minute or more. Or import a file that somebody you trust gave you:

    fvm image build dev images/dev                            # or: playground images/playground
    fvm image import dev dev.fvmimg SHA256                    # SHA256: the checksum that came with the file

## Everyday use

**One command.** `fvm run` passes input, output and the exit status through, as if the command ran locally. Three exit
statuses are special: 123 means that no place was free in time (only with `-W`), 124 that the time limit was reached, 125
that the VM failed (but a command can also return these itself). Every run starts from the same state.

**A shell.** Without a command, `fvm run dev` opens a shell in your terminal, and `fvm exec job1` one in a VM that stays.
Colours, editors, Ctrl-C and changing the size of the window work as usual. For any other program that needs a terminal,
use `-T`: `fvm run -T dev -- python3`. When you leave the shell, the VM is thrown away.

**How fast was it?** At a terminal, `fvm` shows how long the VM took to start, until your command ran:

    ⚡ VM ready in 9.6 ms

⚡ is below 15 ms, 🚀 below 30, 🐇 below 100, 🚲 below 500, 🐢 below 2000, and 🐌 is anything slower. If the output of `fvm`
goes to a program or a file, this is left out.

**A VM that stays.** Files and background processes are kept until `fvm stop`. `fvm ls` lists these VMs.

    fvm start -n user dev job1
    fvm push job1 ./project /work                             # copy a directory in
    fvm exec -w /work -t 120 job1 -- npm install
    fvm pull job1 /work ./result                              # copy it out; ./result must not exist yet
    fvm stop job1

Commands do not wait for each other: several people, programs or AI agents can work in one VM at the same time. Start servers in the background (`sh -c 'server >/dev/null 2>&1 &'`).

**Servers in a VM.** To open a web page or database that runs in a VM that stays, forward its port to your computer:

    fvm forward job1                                          # lists the ports that are in use in the VM
    fvm forward job1 8080                                     # until Ctrl-C, 127.0.0.1:8080 leads to it

This works at any time, also for servers that only listen on `localhost`, and for VMs without a network. The VM cannot use it
to reach anything.

**A VM that keeps its disk.** With `--keep`, a VM is still there after you stop it, or after the computer was switched off:

    fvm start --keep dev box                                  # its disk starts as a copy of the image
    fvm stop box                                              # programs get 10 s to end; the disk stays
    fvm start box                                             # continue with everything that is on it
    fvm rm box                                                # delete it for good

Only the disk is kept, not running programs, nor files in `/tmp`. [Services that start at
boot](docs/images.md#start-services-at-boot) are running again. `-n` and other options are not remembered, so
give them at each start.

The disk grows by itself when the VM needs more, whatever the `size` in the image's recipe. What the VM deletes, you get back when
it is stopped. The last tenth of your disk, or 10 GB of a big one, is not touched. For code that you do not trust, set a limit at
each start: `fvm start -q 20000 box` lets the disk become 20000 MiB at most.

**Many jobs at once.** `ultravm` runs a swarm: each job gets its own new VM, and all results end up in one directory.

    ultravm run --count 100 --results tries -t 60 -i . dev -- ./try.sh {}
    ultravm show tries                                        # how many succeeded, and what went wrong with the others

If you stop it, no VM stays behind, and `ultravm resume tries` runs the rest. `ultravm setup one,two,three dev` prepares other machines over `ssh`, and with `--on one,two,three`, the jobs run there. [More about swarms](docs/swarms.md).

**Many VMs at once.** Start as many as you like, for example for a group of AI agents. So that they do not use up your
computer's memory, set a limit once. It holds for all your VMs together, and further ones wait in line:

    fvm limits vms=24 memory=20000                            # at most 24 VMs, which may use at most 20000 MiB
    fvm limits                                                # shows how much of that is taken

[How to choose the numbers](docs/many-vms.md).

**Settings with a name.** Instead of repeating options, give them a name. `fvm show` lists all there are:

    fvm new build dev                                         # a setup named build, with the image dev
    fvm run build -- pip download requests                   # "blocked ... To allow this: fvm allow build pypi.org"
    fvm allow build pypi.org files.pythonhosted.org
    fvm show build                                            # all settings, and how to change them

They are kept in `fvm.toml`, which you can commit. See [setups](docs/setups.md).

**Network.** A VM has no internet access until you allow it, one server at a time as above, or with the option `--allow NAME`.
`*.example.com` stands for everything below `example.com`, and `github.com:22` for another port than 80 and 443. `-n user` opens all
of the internet instead. Neither gives access to your computer or local network. For servers in the VM, use `fvm forward`.

**Your own image.** Write a directory with a `recipe` and a `setup.sh` that installs what you need, then run
`fvm image build NAME DIRECTORY`. See [images](docs/images.md). A recipe can be a single line, `base = debian:12`. To keep the
images of a project in its own directory instead of your home directory, run `fvm init` there first.

**From a running VM.** `fvm save job1 ready` makes an image from what is on the disk of `job1`. So one agent can prepare a VM
with internet access, and others get copies [without it](docs/images.md#make-one-from-a-running-vm).

**With an AI agent.** Tell it to read [docs/agents.md](docs/agents.md). It says how to use `fvm` without leaving things all over
your computer.

`fvm` without arguments lists all options.

## What untrusted code can and cannot do

| | |
|---|---|
| Files | It sees the image and what you copy in. Its changes are lost when the VM ends, unless you started it with `--keep`, or `pull` them, which has no size limit |
| Network | None. With `--allow NAME`: this server on the internet. With `-n user`: all public IPv4 addresses and name lookups, but not your computer or private networks |
| Memory and CPUs | What the image specifies; 4 GB and 4 CPUs for `dev` |
| Disk writes | 4 GB by default (`-q MIB`), kept in your computer's memory. So a `dev` VM can take up to 8 GB of it in total. After that, writes fail. With `--keep`: to a file on your disk, until that is nearly full or the limit from `-q` is reached |
| Time | Unlimited, unless you set `-t SECONDS` for a command |

What this does **not** protect you from:

- **Bugs in KVM or the processor.** The VM is separated from your system by KVM, a part of Linux, and by a sandbox around
  the program that runs the VM. A bug in KVM itself gets past both.
- **Mistakes in this project.** It is a prototype that nobody independent has reviewed. It was tested on two computers with
  AMD processors, and for an hour on Intel, in rented machines at AWS.
- **Leaks through the internet.** Code with `-n user` can send away everything it sees, including the project you copied in.
  With `--allow` it can still send it to the servers you allowed, and [some of them](docs/security.md#allowed-servers) pass things on.
- **What you take out.** Files from `pull` are as untrusted as the code: look before you run a build script or open the
  directory in an editor or git. The same goes for output, which can contain control codes for your terminal.
- **Heavy use.** CPU time and network traffic are not limited, and the number of VMs only if you set
  [limits](docs/many-vms.md).

[Security](docs/security.md) explains the layers and how they are tested.

## How fast

Median times on a desktop with a Ryzen 5 3600, with the image in memory, where Linux keeps it after the first use:

| | |
|---|---|
| Start a VM with a minimal Linux (Alpine) from a snapshot | 4.0 ms |
| Start a VM with Debian, Python and numpy already loaded | 4.6 ms (238 ms without a snapshot) |
| `fvm run dev -- true`, everything included | 10.6 ms |
| `fvm exec` in a running VM | 1.1 ms |
| Boot Linux normally, without a snapshot | 45.9 ms |

On a laptop with a Ryzen AI 9 HX 370, 100 VMs started at once from the numpy snapshot were ready in 77 ms and used about
2.5 MB of memory each, because they share what they do not change. The first start after a reboot
has to read from disk. On the laptop's SSD, `fvm run dev -- true` then takes 42 instead of 23 ms.
[Performance](docs/performance.md) has the details.

## More

- [How it works](docs/how-it-works.md), including what the VM lacks compared to a real computer
- [Web terminal](docs/web.md): give others a VM in their browser
- [Images](docs/images.md): write, build, share
- [For AI agents](docs/agents.md): the short version, to point an agent to
- [Swarms](docs/swarms.md): run many jobs, each in its own VM, and collect the results
- [Many VMs at once](docs/many-vms.md): what a computer can take, and how to set limits
- [Security](docs/security.md), [performance](docs/performance.md)
- [Using the hypervisor directly](docs/hypervisor.md), for example to take a snapshot of your own program
- [Building and releasing](docs/building.md)
- [Contributing](CONTRIBUTING.md)

The licence is [GPL-2.0-only](LICENSE), except for the parts of Linux it builds on, which keep theirs.
