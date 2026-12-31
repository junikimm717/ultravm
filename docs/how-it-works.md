# How it works

For users who want to know what happens behind `fvm run`, and for contributors looking for their way around.

## The pieces

| Piece | What it does | Source |
|---|---|---|
| `fvm` | The command you use. Starts VMs, sends them commands, copies files, forwards ports | [`src/cli/`](../src/cli/) |
| `fvm-image` | Builds, imports, exports and saves images. `fvm image` and `fvm save` call it | [`src/cli/`](../src/cli/) |
| `fastvm` | The hypervisor: the program that is one virtual machine. It provides the memory, disks and network card; KVM, a part of the host's Linux, runs the processor | [`src/vmm/`](../src/vmm/) |
| `fvm-agent` | A small program inside the VM that runs the commands `fvm` sends, and connects to the VM's ports for it | [`src/agent/`](../src/agent/) |
| `vmlinux` | The Linux kernel inside the VM: version 7.3.11 with 12 patches and a reduced configuration | [`kernel/`](../kernel/) |
| `fvm-web` | Optional: a server for [terminals in the browser](web.md). It uses `fvm` like you do | [`web/`](../web/) |
| `ultravm` | Optional: runs [swarms of jobs](swarms.md), each with an `fvm run` of its own | [`swarm/`](../swarm/) |
| `passt` | A separate project. Connects a VM to the internet without needing root | |

"Host" means your computer, "guest" what runs inside the VM.

## What happens during `fvm run`

    your computer (host)                                  the VM (guest)

    fvm ----- starts -----> fastvm ----- KVM ----------> Linux, already running
     |                        |                            |
     |                        +-- memory: the snapshot     +-- fvm-agent, waiting
     |                        +-- disk: the image          |      |
     |                        +-- passt, if -n user        |      +-- your command
     |                                                     |
     +<=== command, input, output, exit status ===================+

1. `fvm` checks that the image has a snapshot for this computer. If not, it makes one, which takes a few seconds.
2. It starts `fastvm`, which maps the saved memory and the disk privately: many VMs share the same data, and a page is
   copied only when a VM changes it. This is why starting takes milliseconds even if the VM has gigabytes of memory. On some
   file systems, they can share it in [huge pages](performance.md#sharing-memory-in-huge-pages), which is faster.
3. `fastvm` locks itself into a [sandbox](security.md), restores the state of the processors, and loads the memory that VMs of this
   image are known to need [at once](performance.md#loading-memory-at-once). Then it lets the guest run.
4. The guest continues exactly where the snapshot was taken. Its kernel first gets new random numbers and the current time.
5. The agent receives the command through a byte channel, which is not the network. It runs it and sends back the output.
6. When the command is done, `fvm` ends the VM. Everything it wrote is gone.

A VM that goes on running [gives memory back](many-vms.md#ai-agents-that-work-in-vms) as soon as it is free.

`fvm start` does the same but leaves the VM running. Such a VM needs more than one line, because several commands can run in it at
once. So VMs have a second device, a virtio-vsock, which provides up to 64 direct connections to the agent. This is no network
either, and only the host can open them. Each `exec`, `push`, `pull` and `save` uses one. With `fvm forward`, so does each
program that connects to the port, and the agent connects to the port inside the VM.

## Reaching only some servers

A VM that was started with `--allow` has no connection to a network either. Instead, a second process of `fvm` on the host, the
gatekeeper, opens connections for it, and the agent in the VM pretends to be the internet:

1. A program looks up a name. The agent asks the gatekeeper whether it is allowed. If not, the name does not exist, and the
   gatekeeper notes it for the message at the end. If it is, the agent makes up an address for it. Nobody outside learns of this.
2. The program connects to that address. All connections lead to the agent, which knows the name that belongs to the address.
3. The gatekeeper keeps a few direct connections to the agent open. The agent takes one of them, and sends the name and the port.
4. The gatekeeper checks them against the list, looks up the real address, makes sure that it is on the internet, connects, and
   passes on the data in both directions.

So the VM never opens a connection to the host, and `fastvm` does not know about any of this. The agent does its part in a network
namespace, a separate set of network settings of Linux, which is part of the snapshot. Starting takes about 2 ms longer
with `--allow` (measured on one laptop).

Only TCP works this way, so there is no `ping` and no HTTP/3; programs then use HTTP/2 or older. Up to 56 connections can be open at
once, and others wait for their turn.

## VMs that keep their disk

Usually, all VMs of an image share its disk, and what one writes stays in memory until it ends. With `fvm start --keep`, a VM
gets a copy of the disk in a file, and writes there. File systems such as btrfs and XFS can make this copy at once, because both
files share their content until one changes. On others, such as ext4, it is a real copy: this takes a moment for
big images, and as much space again. That is only at the beginning.

The disk is not limited to the size of the image's. When its file system is full, the kernel in the VM asks `fastvm` for more. That
makes the file longer, the kernel enlarges the file system while it is in use, and the program that wanted to write goes on after a
few milliseconds. `fastvm` decides how much there is to have: it leaves a tenth of your disk free, at most 10 GB, and
counts what this VM has been promised but not used yet. `df` in the VM includes what the disk could still grow by. When
the VM stops, it tells `fastvm` which parts are no longer in use, and their space is free again on your computer. The file system
stays at its new size, but that costs nothing.

The snapshot of the image fits the first start. Afterwards the disk has changed, and a snapshot that remembers an older
state of the file system would destroy it. So `fvm` deletes the snapshot's key, the file that says what it fits, before the VM
runs, and `fvm stop` makes a new snapshot by booting the disk. This takes one to three seconds, and longer
if services take long to start: a server in the foreground of `/etc/rc.local` adds 5 seconds. If there was no orderly stop, for example after a power failure, the next `fvm start` does it.

Whatever a program has written with `fsync` is on the computer's disk, so databases are as safe as elsewhere. Two VMs with the same
disk would destroy it as well. That is why `fastvm` locks each disk that it writes to, and `fvm` cannot start the VM twice.

## Copying a running VM

`fvm fork` and `fvm checkpoint` save a VM while it goes on. The file only has what has changed since the VM was started. For the rest, the
copy uses the same files as the original: the snapshot of the image, and what was saved before. Such a file is called a layer.

1. `fvm` creates the file and hands it to `fastvm`. The agent in the VM asks the VM's kernel to begin.
2. The kernel tells `fastvm` which memory is free. That is often most of what has changed, because programs leave a lot behind when they end, and it
   is not saved.
3. While the VM is running, `fastvm` saves what has changed. KVM records what the VM writes to meanwhile, and that is saved again.
4. All processors of the VM stop. The last changes, usually less than 2 MB, are copied to a buffer, together with the state of the processors and devices.
   This takes about 0.1 ms, and longer if programs write to a lot of memory at that moment.
5. The VM goes on, and `fastvm` writes the buffer to the file. Copies can start.

Recording what a VM writes to makes it slower, so that is only on during these steps. When a VM is saved again, its memory is compared with the
last file, and only the differences are stored. After 63 layers, the next one takes the place of all of them, except for the image.

The files are in `layers/` next to the images. Each VM has a lock on those that it uses. `fvm` deletes a file when nobody has a lock on it, no checkpoint
is called by it, and no other file is based on it.

The copy gets new random numbers and the current time, like every VM (see [below](#why-copies-of-a-vm-do-not-get-in-each-others-way)). But programs
that were running go on with what they have in memory. If one has already created a key or a random number, all copies have the same.

## Images and snapshots

An image is a disk that works on any computer. A snapshot is the memory and processor state of a VM that was started from
that disk. It only works with

- the same build of `fvm`, because it contains the state of its devices and its kernel, and
- the same processor model and clock frequency, because Linux adapts its own code to the processor while it boots.

That is why only images are shared, and each computer makes its own snapshots. `fvm` notices when a snapshot no longer fits,
for example after an update, and makes it again.

Images are stored under their ID, and a name is a small file with the ID of its current and its previous image. Whoever uses an image has a
lock on one of its files, which Linux removes when the process ends, however that happens. So each command that changes a
name can delete what nobody needs, without a program in the background that keeps count.

## Why copies of a VM do not get in each other's way

All VMs started from one snapshot begin with the same memory, including the state of the random number generator. Without
care, two of them would create the same encryption keys. So all virtual processors are stopped while the snapshot is taken,
and before any other code runs in a copy, the kernel mixes a new secret from the host into its random number generator. Then it
sets the clock. The tests start many copies and compare their random numbers.

This covers random numbers from the kernel, and everything that starts after the snapshot, such as the command of `fvm run`.
It does not cover what programs hold that were already running at that moment. In your images, these are the
[services that start at boot](images.md#start-services-at-boot) and what `warm.sh` leaves running: all VMs of the image have the same
copy of them. [What such a program must do](hypervisor.md#what-your-program-must-do-afterwards).

## What the VM offers, and what it lacks

The kernel has every system call of a standard 64-bit x86 Linux. On Debian 12, a [test script](../tests/guests/) checks
32-bit programs, namespaces, cgroups v2, overlayfs, loop devices, io_uring, BPF, Landlock and userfaultfd. Protections
against processor bugs are on, except one that only matters on Intel Skylake (call depth tracking).

Limits:

- The devices are a serial console, disks, and at most one each of network card, channel for the agent, and device for direct
  connections (vsock). There is no PCI, ACPI, USB or graphics.
- There is no NFS client, and kernel module signatures are not supported.
- `poweroff` stops the guest but does not end the `fastvm` process. Use `reboot` instead, which does.
- The guest kernel is always at the same address in memory (no KASLR), which makes attacks on the *guest* kernel easier.
- Disk operations run on the virtual processor that asked for them, so a slow disk holds up that processor.
- `fastvm` tells the kernel that its memory starts out as zeros (`memblock.prezeroed` on the kernel command line). Do not
  pass this option when you start the kernel with another hypervisor, unless that is true there as well.
