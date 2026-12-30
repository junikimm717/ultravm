# A Python program that is already warmed up

Importing large libraries and preparing data often takes longer than the work itself. Here a program does that part
once, in a virtual machine, and then asks for a snapshot: a copy of the whole running machine on disk. Every VM started
from the snapshot continues at that point in the program.

This is different from `fvm run`, whose snapshot contains a small agent that waits for a command. Use the way shown here
if you always run the same program.

| File | What it does |
|---|---|
| `make-snapshot.sh` | runs on your machine: copies a disk image, installs the program into it, takes the snapshot |
| `setup.sh` | runs in the VM, once: installs packages |
| `init.sh` | runs in the VM as its first process: starts one of the other two |
| `app.py` | the program |

## Try it

You need `/dev/kvm`, `passt` and `debugfs` and `e2fsck` (from e2fsprogs). Run this in the top directory of the repository:

    make
    build/fvm image build test images/test
    examples/warm-python/make-snapshot.sh ~/.local/share/fvm/images/$(build/fvm image id test).ext4 build/warm
    build/fastvm -r build/warm.snap

The second command makes a small Debian image from [images/test](../../images/test/recipe). The third one copies the disk
of that image and leaves the original alone. Any image made by `fvm image build` will do, as long as it is based on Debian.
`fvm` keeps the disks in `~/.local/share/fvm/images`, or in `$FVM_HOME/images` if you set that. Do not use a disk that you
unpacked by hand without root: the files in it have the wrong owners, and `apt-get` fails.

The last command starts a VM, and you can repeat it as often as you like, also in parallel. Each one prints a line like
this and ends:

    {"random_before_seeding": 0.344, "random": 0.755, "urandom": "b3c811721056", ..., "inversion_ms": 8.39}

## Things to know

- `random_before_seeding` is the same in every VM. Random number generators inside a program are part of the snapshot,
  so the program has to seed them again after it. Random numbers from the kernel are different in every VM.
- Open network connections do not survive. Open them after the snapshot.
- The snapshot only works on the kind of CPU and with the version of `fastvm` that made it. Make it again after an update.
- The VMs from the snapshot have no network card. To give them one, add `-n user` to both commands: the one that makes
  the snapshot, in `make-snapshot.sh`, and the one that starts a VM.
