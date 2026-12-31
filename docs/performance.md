# Performance

For people who wonder where the time goes, or want to make it faster without breaking anything.

## The computers

All numbers are from one of these. Times are medians.

- **Desktop:** Ryzen 5 3600. The measured program has a processor core to itself, turbo is off, and so are huge pages (memory
  in pieces of 2 MB instead of 4 KB, which makes setting up a VM's memory much cheaper). Repeated runs of one build agree
  within about 0.1 ms, but building again moved the result by 0.5 ms. Do not trust smaller differences.
- **Laptop:** Ryzen AI 9 HX 370, with huge pages. Several milliseconds of noise.

## Booting

Measured from just before the hypervisor is started until the first program in the VM runs. Desktop, 512 MB of memory:

| | 1 CPU | 4 CPUs |
|---|---|---|
| Linux with its default configuration, in `fastvm` | 415 ms | 426 ms |
| Our kernel, in `fastvm` | **46 ms** | **51 ms** |

Laptop, 8 runs each:

| | |
|---|---|
| QEMU (`q35`, a full PC), Fedora's kernel | 510 ms |
| QEMU (`q35`), default configuration | 660 ms |
| QEMU's minimal machine (`microvm`), default configuration | 389 ms |
| QEMU's minimal machine, our kernel | 53 ms |
| `fastvm`, our kernel | **33 ms** |
| `fastvm`, our kernel, 4 CPUs, 8 GB of memory | **38 ms** |

### Where the time was

Most of it went into work that a VM does not need, or that was done in a slow way:

| Cost | What Linux or the hypervisor was doing | What we did |
|---|---|---|
| 240 ms | Sleeping, while detecting how an old serial port signals the processor | Turned the detection off in the configuration |
| ~28 ms per GB of memory | Preparing its records about every page of memory, reserving a buffer for old devices, and zeroing memory that was already zero | Prepare most records later, in the background; skip the rest (patches 5 and 7). VMs with more than 1 GB get only 128 MB below the 4 GB line, because Linux can only postpone the work above it |
| ~20 ms per additional CPU | Checking in a loop that the clocks of all CPUs agree | The hypervisor tells Linux that they do (`tsc=reliable`), if the host has already checked its own |
| ~16 ms | Copying the kernel's memory page by page on first change, as it was mapped from its file | Read the kernel into memory in one go |
| ~15 ms | Preparing the tracing system: for every name to be replaced, all descriptions were searched again | Search once for all names (patch 3) |
| ~11 ms | Fully decoding the instructions at ~46,000 places that have to be adapted to the processor | Recognize the common case by its first byte (patch 1) |
| ~9 ms | Sorting a table of function calls, twice per boot | Sort it when the kernel is compiled (patch 2) |
| ~56 ms (laptop) | Setting up guest memory in pieces of 4 KB | Ask for huge pages; the host must allow them |

Two smaller patches avoid needless work: number 4 stops a text search from measuring the whole text before it starts, and
number 6 skips a debugging aid that fills freed memory with a pattern. Patches 8 and [11](#packing-memory-before-the-snapshot) are for snapshots, 9 and 10 are for [disks that grow](how-it-works.md#vms-that-keep-their-disk). All are in [`kernel/patches/`](../kernel/patches/).

## Starting from a snapshot

Time until the program in the VM runs again, with the sandbox on, on the desktop:

| | Normal boot | From a snapshot |
|---|---|---|
| Minimal Linux; the snapshot is of an Alpine shell | 45.9 ms | **4.0 ms** |
| Debian with Python and numpy loaded | 238 ms | **4.6 ms** |

With the `fvm` command around it, for the image `dev`, from start to finish:

| | Laptop | Desktop, on two cores |
|---|---|---|
| `fvm run dev -- true` | 10 ms | 14 ms |
| `fvm run dev -- bash -lc true` | 17 ms | 19 ms |
| `fvm run dev -- python3 -c 1` | 35 ms | 29 ms |
| `fvm exec` of `true` in a running VM | 2.4 ms | 1.2 ms |

On the laptop, 100 copies of the numpy VM, started at once, were ready in 77 ms and needed about 2.5 MB of memory each.

`fvm forward` moves about 200 MB/s in each direction at the same time on the laptop, and a round trip takes 0.1 ms.

About 0.7 ms of a start is the sandbox. Most of the rest is memory.

### Loading memory at once

A new VM has all of its memory mapped to the snapshot, but none of it loaded. If nothing is done about that, the guest stops at every
page of 4 KB that it uses for the first time, and waits until Linux has mapped or copied it. For `fvm run dev -- true`, that
happens more than a thousand times, one after another, on a single core.

But every VM of an image begins with nearly the same pages. So when `fvm` prepares an image, it starts a copy that runs a shell, and the
[`typical`](images.md#write-a-recipe) command of the image if it has one, and records which pages these read, and which they write
(`fastvm -W`). For `dev`, these are 9 and 6 MB. Later VMs load them before the guest runs, with all threads that `fastvm` has anyway:

1. **Copy** the pages that will be written. On the laptop, this costs hardly any time: KVM makes `fastvm` wait for 1 to 2 ms after
   it has created a VM, and the copying happens during that.
2. **Map** all of them into the VM, each virtual CPU a part. Pages that are only read stay shared between all VMs.

This turns waiting into work for several cores, so it helps most where some are idle:

| `dev` image, medians | One page after another | At once |
|---|---|---|
| Laptop: `true` | 18.7 ms | **10.4 ms** |
| Laptop: `bash -lc true` | 31.9 ms | **17.3 ms** |
| Laptop: `python3 -c 1` | 43.6 ms | **35.0 ms** |
| Laptop: 160 VMs with `true`, 24 at a time | 1.8 ms each | **1.2 ms each** |
| Desktop, on two cores: `true` | 14.6 ms | **13.8 ms** |
| Desktop, on two cores: `bash -lc true` | 24.6 ms | **19.4 ms** |
| Desktop, on two cores: `python3 -c 1` | 28.1 ms | 29.2 ms |
| Memory of an idle VM, laptop | 4.5 MB | 8.3 MB |

Recording a `typical` command as well is a trade. With `python3 -c 'import json, ssl, urllib.request'` for the `dev` image, on the laptop:

| Medians | Only a shell | And `typical` |
|---|---|---|
| This command | 73.9 ms | **57.9 ms** |
| ... 24 at a time | 8.5 ms each | **6.4 ms each** |
| ... with the snapshot on disk | 186 ms | **91 ms** |
| `true` | **8.4 ms** | 11.1 ms |
| Memory of an idle VM | **8 MB** | 18 MB |

So it is good for images whose VMs all do the same, and `dev` does not use it. On the desktop with two cores, this was only
tried with `python3 -c 1`, which took 26 instead of 29 ms, while a shell took 22 instead of 19 ms.

Copying needs Linux 5.14 or newer on the host, and mapping needs 6.11. Without them, VMs start as in the first column. This was only
measured on AMD processors.

### Packing memory before the snapshot

VMs share the memory of the snapshot until they write to it. Linux prefers to hand out small pieces of free memory first, and those lie
between the files that are to be shared. So a new VM wrote to pages all over its memory, and the host had to copy each.

Just before the snapshot, our kernel now takes these small gaps away, and clears free memory that was used before (patch 11). New
memory then comes from areas that are completely free, which the host provides at once, in pages of 2 MB where it can. Starting Node.js in a new
VM of `dev` writes to 1500 instead of 3700 pages of the snapshot. This only happens when an image is prepared, which takes about a
second longer. It never happens in running VMs. If a VM runs short of memory, its kernel gives the gaps back: a program could use
3850 of 4096 MB, with and without packing.

| `dev` image, medians | Without | With |
|---|---|---|
| Desktop, on two cores: `true` | 14.0 ms | **10.5 ms** |
| Desktop: `bash -lc true` | 21.1 ms | **17.9 ms** |
| Desktop: `python3 -c 1` | 29.9 ms | **25.9 ms** |
| Laptop, 24 at a time: `python3 -c 1` | 3.1 ms each | **2.6 ms each** |
| Laptop, 24 at a time: `node -e 1` | 13.7 ms each | **10.8 ms each** |
| Size of the snapshot | 340 MB | 295 MB |

For a single VM on the laptop, and for programs such as gcc or npm, there was no difference that stood out from the noise.

### Sharing memory in huge pages

What a VM has not loaded in advance, it still gets page by page. That is slow in pages of 4 KB, and quick in pages of 2 MB. So `fvm`
asks Linux to keep the snapshot in memory in such huge pages, and `fastvm` maps them into every VM. The VMs share them like the small
ones. If a VM writes to one, it falls back to small pages there, which is why [packing](#packing-memory-before-the-snapshot) matters.
Nothing has to run in the background, and Linux can drop this memory at any time, like that of any other file.

**This depends on the file system** with your images. `fvm` keeps them in `~/.local/share/fvm`, or where `FVM_HOME` points to:

| File system | Huge pages | Copy of a 1 GB disk for `--keep` |
|---|---|---|
| XFS | Yes, tried with Linux 7.2 | At once |
| ext4 | Yes with Linux 7.2, not with 6.12 | Has to copy the data |
| btrfs | No: it keeps files in pieces of 256 KB at most, unless its experimental features are compiled in | At once |

So XFS suits a server for many VMs best. Where it is not possible, VMs start as fast as without huge pages.

Laptop, `dev` image, medians of 9 runs. All ran at the same time in turns, ext4 in a file on the same SSD:

| | btrfs | ext4, without huge pages | ext4 |
|---|---|---|---|
| `true` | 10.4 ms | 10.6 ms | 9.0 ms |
| `python3 -c 1` | 28.5 ms | 25.2 ms | **18.5 ms** |
| `python3 -c 'import json, ssl, urllib.request'` | 55.3 ms | 64.6 ms | **41.8 ms** |
| `node -e 1` | 129 ms | 142 ms | **66 ms** |
| `g++` with a small file | 256 ms | 298 ms | **188 ms** |
| `npm --version` | 427 ms | 459 ms | **363 ms** |
| 24 at a time: `python3 -c 1` | 2.6 ms each | 2.5 ms each | **2.1 ms each** |
| 24 at a time: `node -e 1` | 10.7 ms each | 10.7 ms each | **7.8 ms each** |

### When the files are not in memory

The numbers above are for the normal case: Linux keeps files that were used lately in otherwise unused memory. No RAM disk is
needed. After a restart of the computer, or if other programs needed the memory, the snapshot has to be read from disk again.
Many VMs share it, so only the first one is slower. `fastvm` then requests all recorded pages from the disk at once, too.

Medians of 12 runs, with a pause before each. The files were removed from memory with
`posix_fadvise(POSIX_FADV_DONTNEED)`:

| | In memory | From disk |
|---|---|---|
| Laptop, NVMe SSD, encrypted: `true` | 10 ms | 29 ms |
| Laptop: `python3 -c 1` | 35 ms | 79 ms |
| Desktop, hard disks: `true` | 14 ms | 358 ms |
| Desktop: `python3 -c 1` | 29 ms | 945 ms |

What we tried and did not keep:

- **Copying all recorded pages**, also those that a VM only reads. Each VM then needed 27 MB, and 300 at once took longer.
- **Copying from the very beginning**, while the VM is created. Both need the same lock in Linux, so they only waited for each
  other.
- **Recording everything that `warm.sh` runs:** each VM then needed over 20 MB, and `true` took 11 to 15 instead of 9 ms. Loading only what
  these programs read, and not what they write, cost no memory but helped little.
- **Keeping programs out of the snapshot's memory**, as the virtual disk delivers up to 8 MB at a time, and not 4 KB. Alone, `node -e 1` took 113
  instead of 128 ms. But the VMs no longer shared it: each needed 114 instead of 26 MB, and 24 at a time were slower.
- **Reading the whole file, or storing it without compression:** no difference.

## Copying a running VM

Measured on the laptop, with a VM of 1 GB in which a web server ran and 200 MB of files were in memory. Its files were in the
computer's memory, unless it says otherwise.

| | |
|---|---|
| All processors of the VM stand still | 0.1 ms; 0.6 to 0.8 ms, and rarely up to 6 ms, while programs rewrite memory all the time |
| `fvm fork a b`, until `b` has run its first command | 35 ms, and 25 ms without the 200 MB |
| 8 copies at once | 46 ms |
| 32 copies at once | 101 ms |
| `fvm checkpoint`, until it would survive a power failure | 38 ms, and 122 ms the first time |
| `fvm start` from a checkpoint | 7 ms, as from an image |
| `fvm run` from a checkpoint that has to be read from the SSD | 20 ms, and 13 ms for the image |

The first run of a program in a copy is 10 to 20 % slower than in the original, because the copy still has to get each page of memory that it uses.
A VM is not slower for being able to be copied.

What made it fast:

- **Leaving out free memory.** In a VM that had just built a project, 815 of the 984 MB that had changed belonged to programs that had ended.
- **Copying while the VM runs.** Copying everything while it stood still took 40 ms.
- **Comparing with the last file.** A second copy then takes 9 MB instead of 200.

What did not help: having KVM record all the time what changes makes the VM 38 % slower. Loading all changed memory before a copy
starts costs 170 MB for each, and made its first program at most 8 % faster.

## Once a program runs

A program computes as fast in a VM as outside of it. To see that, it has to be the same program: Debian's Node.js 18 takes 45 ms to start,
in a VM and directly on the laptop, while a newer one takes 18 ms.

| Node.js 18, laptop, medians of two series | In a VM | Directly |
|---|---|---|
| `node -e 1`, not for the first time | 44 and 47 ms | 45 and 47 ms |
| Adding numbers, 300 million times | 312 and 313 ms | 320 and 419 ms |
| Creating two million objects | 275 and 294 ms | 247 and 255 ms |

The first start of a program in a new VM is slower, because its memory has to be loaded: about 130 ms for `node -e 1`.

The disk is no bottleneck either, as writes stay in memory. Unpacking 6000 small files took 40 to 60 ms, and 31 to 34 ms in a directory
that is only in memory. `fsync` takes 0.17 ms, half as long as on the laptop's SSD. The option `noatime` of ext4, and other schedulers in the
VM's kernel, made no difference that stood out from the noise. With `nobarrier`, `fsync` took 0.13 ms.

## How to measure without fooling yourself

`fastvm -v` prints a timeline of its own steps when the VM ends. The tools for comparisons are in [`bench/`](../bench/).

- **Give the stopwatch its own core.** If the program that measures shares a core with the VM, it may not notice that the VM
  is ready until the kernel's scheduler next looks at that core. This happens at a fixed interval, the scheduler tick: every
  1 ms on many systems, 4 ms on others. On the desktop, starts from a snapshot seemed to take 4.25, 7.8 or 11.8 ms and
  nothing in between: steps of 4 ms. This hid that one change made no difference and another one did harm.
- **Compare medians of many runs**, and look at the spread. Ignore the first runs, when files are not in memory yet.
- **Repeat the whole comparison**, not only the runs in it. For big programs such as gcc or Node.js, medians on the laptop differed by up to 40%
  from one series to the next, and seemed to show gains that were none.
- **Build again before believing a small gain.** The same source can differ by 0.5 ms from build to build.
- **Say which computer.** Huge pages alone turn some improvements into losses.
- **Measure to the point that matters:** the first output of a program in the VM, not the moment the hypervisor is ready.
