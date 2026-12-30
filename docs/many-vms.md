# Running many VMs at once

For people who start VMs by the dozen or by the thousand, for example for a group of AI agents that each try something out.
If they are independent jobs, [`ultravm`](swarms.md) starts them for you and collects the results.

## What one computer can do

Measured on a laptop with 24 processor threads (Ryzen AI 9 HX 370) and 32 GB of memory, with the `playground` image:

| VMs that wait for input | All ready after | Memory for each | All gone after |
|---|---|---|---|
| 100 | 0.08 s | 5 MB | 0.01 s |
| 1000 | 1.3 s | 6 MB | 0.2 s |

They need so little because they share all memory that they have not changed. A VM that works needs more: compiling a
small C program and running a few lines of Python took 45 to 85 MB, and a big build can take gigabytes.

So starting is not the problem. Two other things are:

- **Memory.** If all VMs together want more than there is, Linux ends programs to get some back, and not only VMs.
- **Processors.** More busy VMs than processor threads do not get more done. 300 such jobs took 6.5 s when all ran at once,
  and 4.0 s when only 24 did.

## Limits

    fvm limits vms=24 memory=20000

From now on, a VM that does not fit waits until others have ended. So you can start everything at once, and `fvm` spreads it
out. It is one setting for all your VMs, also those of the [web terminal](web.md), because a limit that some programs do not
know about would not protect anything.

| | What it counts | A good start |
|---|---|---|
| `vms=N` | VMs that are running, whether busy or not | The number of processor threads (`nproc`). More if the VMs often wait, for example for the answer of an AI model |
| `memory=MIB` | What the VMs *may* use: the memory of their image, and the disk writes that `-q` allows, which are kept in memory | About 70% of your memory |

With `memory`, VMs cannot use up more than you allow, but fewer of them fit than usually would. A VM of the `dev` image
counts as 8 GB: 4 GB of memory and 4 GB of disk writes. To fit more:

- allow fewer disk writes: `fvm run -q 500 ...`
- make an [image](images.md) with less `memory`
- use VMs with `--keep`, which write to a file: only their memory counts. This is slower where disks are slow
- or set `memory` higher than you have, or leave it out and only use `vms`. This works well as long as few VMs use all that
  they may, but then nothing guarantees it.

Good to know:

- VMs start in the order in which they came. A big one can hold up smaller ones behind it, but is never left waiting forever.
- `-t` does not count the time in line. To wait for at most 10 seconds: `fvm run -W 10 ...`. If there was no place, the exit
  status is 123. After a second in line, `fvm` says on stderr that it is waiting.
- A VM from `fvm start` keeps its place until it ends, even if nothing runs in it. If a program waits for a new VM while
  it keeps others that it only stops later, and the limit is reached, it waits forever. Use `-W` there.
- New limits count at once, also for VMs in line. They do not end VMs that are running. VMs that were started while there were
  no limits are not counted.
- Not counted are the few MB that each VM needs besides its own memory, the internet connection (`-n user`), and VMs that
  prepare an image.
- The limits are for one user on one computer. `ultravm` can [spread jobs over several computers](swarms.md#on-several-machines), each with limits of its own.

## How it works

There is no program in the background that could crash or hang. The limits are in `~/.config/fvm/limits`. Next to that is an
empty file, `places`. Each VM locks as many bytes of it as it may use MiB of memory, and keeps the file open. Linux removes the
lock when the VM is gone, no matter how it ended. A second lock on the same file is the line: Linux passes it on in the
order in which it was asked for. See [`src/cli/places.c`](../src/cli/places.c).

This was tested on btrfs and tmpfs, not with a home directory on a network.
