# ultravm

Run code you don't trust in throw-away Linux virtual machines (VMs) that start in about 10 milliseconds.

    $ fvm run dev -- gcc --version
    ⚡ VM ready in 6.0 ms
    gcc (Debian 12.2.0-14+deb12u1) 12.2.0

Each VM has its own Linux kernel. It has no network and sees none of your files, unless you say so. Use it for what an AI agent wrote,
a stranger's pull request, or a build script you haven't read.

There are two commands:

- **`fvm`** runs one VM, for a single command or for as long as you need it.
- **`ultravm`** runs hundreds of jobs, each in its own VM, on your computer or on several over `ssh`.

It is fast because nothing boots. `fvm` boots an image once and saves the running machine, memory included. Every VM continues
from that copy, and loads the memory it will need all at once.

**This is a prototype, and nobody independent has reviewed its security.** Read [what it doesn't protect you
from](#what-it-doesnt-protect-you-from) before you rely on it.

## Install

You need Linux on an x86-64 processor, with access to `/dev/kvm`, and four common programs. On Debian, Ubuntu and Fedora, the packages are
called `passt`, `python3`, `zstd` and `e2fsprogs`. The `passt` of Ubuntu 24.04 is too old for building images and for `-n user`: use a newer
Ubuntu, or get it from [passt.top](https://passt.top).

Download the [latest release](https://github.com/junikimm717/ultravm/releases/latest), and install it into `~/.local`. This needs no root:

    curl -LO https://github.com/junikimm717/ultravm/releases/download/v0.2.0/fvm-0.2.0-x86_64.tar.zst
    tar xf fvm-0.2.0-x86_64.tar.zst
    fvm-0.2.0-x86_64/install.sh

If something is missing, such as access to `/dev/kvm` or a permission that Ubuntu requires, it says what to do. Then make the image `dev`,
which has Debian with C and C++ compilers, Python and Node.js. This downloads packages, and takes a minute or two:

    fvm image build dev fvm-0.2.0-x86_64/images/dev

To install elsewhere, uninstall, or build all of it yourself, including the Linux kernel, see [building](docs/building.md).

## Use it

**Run something and throw the VM away:**

    fvm run dev                                           # a shell
    fvm run -i . -w /work -t 60 dev -- make test          # with a copy of this directory, for at most 60 s

**Keep a VM around,** and open a server that runs in it:

    fvm start dev box
    fvm exec box -- uname -a
    fvm forward box 8080                                  # 127.0.0.1:8080 now leads into the VM
    fvm stop box

**Try several things from the same point.** This copies a running VM, with its memory and programs, and takes milliseconds:

    fvm fork box try-a try-b                              # two more, that go on from where box is
    fvm checkpoint box installed                          # or keep that point, and start from it later:
    fvm start installed try-c

**Run a hundred at once** and collect the results:

    ultravm run --count 100 --results tries -i . dev -- ./try.sh {}
    ultravm show tries

**Let it reach the internet, one server at a time.** Give your project's settings a name, here `build`. `fvm` keeps them in `fvm.toml`,
which you can commit, and tells you what it blocked:

    $ fvm new build dev
    $ fvm run build -- pip download requests
    fvm: blocked, because the VM may not connect there:
      pypi.org
    To allow this: fvm allow build pypi.org

For a single run, use `--allow pypi.org` instead.

**Give it to an AI agent:** tell it to read [docs/agents.md](docs/agents.md).

## What it doesn't protect you from

- **Bugs in KVM or the processor.** KVM is the part of Linux that runs VMs. A bug there gets past everything here.
- **Bugs in this project.** The program that runs the VM is locked into a sandbox of its own, and is tested with random hostile
  input, but it is new.
- **Leaks through servers you allow.** Code that can reach GitHub can also upload your project there.
- **Files you copy out.** They are as untrusted as the code that made them.
- **Heavy use.** CPU time is unlimited unless you pass `-t`. A `dev` VM can take up to 8 GB of memory.

[Security](docs/security.md) has the details, and how they are tested.

## How fast

| Median times | Laptop, Ryzen AI 9 HX 370 | Desktop, Ryzen 5 3600, using two cores |
|---|---|---|
| `fvm run dev -- true`, from start to finish | 10 ms | 14 ms |
| The same with `bash -lc true` | 17 ms | 19 ms |
| `fvm exec` in a VM that is running | 2.4 ms | 1.2 ms |

The first start after a reboot has to read from disk: 29 ms on the laptop's SSD, 0.4 s on the desktop's hard disks.
[Performance](docs/performance.md) has more numbers, and where the time goes.

## Documentation

- Use it: [all of `fvm`](docs/using.md), [setups](docs/setups.md), [your own images](docs/images.md), [swarms](docs/swarms.md), [many VMs at
  once](docs/many-vms.md), [a web terminal for visitors](docs/web.md)
- Understand it: [how it works](docs/how-it-works.md), [security](docs/security.md), [performance](docs/performance.md), [the hypervisor on
  its own](docs/hypervisor.md)
- Change it: [building](docs/building.md), [contributing](CONTRIBUTING.md)

The licence is [GPL-2.0-only](LICENSE), except for the parts of others, which keep theirs.
