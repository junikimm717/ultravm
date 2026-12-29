# How it works

For users who want to know what happens behind `fvm run`, and for contributors looking for their way around.

## The pieces

| Piece | What it does | Source |
|---|---|---|
| `fvm` | The command you use. Starts VMs, sends them commands, copies files | [`src/cli/`](../src/cli/) |
| `fvm-image` | Builds, imports and exports images. `fvm image` calls it | [`src/cli/`](../src/cli/) |
| `fastvm` | The hypervisor: the program that is one virtual machine. It provides the memory, disks and network card; KVM, a part of the host's Linux, runs the processor | [`src/vmm/`](../src/vmm/) |
| `fvm-agent` | A small program inside the VM that runs the commands `fvm` sends | [`src/agent/`](../src/agent/) |
| `vmlinux` | The Linux kernel inside the VM: version 7.3.11 with 8 patches and a reduced configuration | [`kernel/`](../kernel/) |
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
   copied only when a VM changes it. This is why starting takes milliseconds even if the VM has gigabytes of memory.
3. `fastvm` restores the state of the processors and devices, locks itself into a [sandbox](security.md), and lets the guest
   run.
4. The guest continues exactly where the snapshot was taken. Its kernel first gets new random numbers and the current time.
5. The agent receives the command through a direct channel, which is not the network. It runs it and sends back the output.
6. When the command is done, `fvm` ends the VM. Everything it wrote is gone.

`fvm start` does the same but leaves the VM running, and `fvm exec` talks to its agent.

## Images and snapshots

An image is a disk that works on any computer. A snapshot is the memory and processor state of a VM that was started from
that disk. It only works with

- the same build of `fvm`, because it contains the state of its devices and its kernel, and
- the same processor model and clock frequency, because Linux adapts its own code to the processor while it boots.

That is why only images are shared, and each computer makes its own snapshots. `fvm` notices when a snapshot no longer fits,
for example after an update, and makes it again.

## Why copies of a VM do not get in each other's way

All VMs started from one snapshot begin with the same memory, including the state of the random number generator. Without
care, two of them would create the same encryption keys. So all virtual processors are stopped while the snapshot is taken,
and before any other code runs in a copy, the kernel mixes a new secret from the host into its random number generator. Then it
sets the clock. The tests start many copies and compare their random numbers.

This covers random numbers from the kernel. Programs that were already running when the snapshot was taken have to do their
part; see [taking a snapshot of your own program](hypervisor.md#a-snapshot-of-your-own-program). With `fvm run` your command
starts after the snapshot, so this does not concern you.

## What the VM offers, and what it lacks

The kernel has every system call of a standard 64-bit x86 Linux. On Debian 12, a [test script](../tests/guests/) checks
32-bit programs, namespaces, cgroups v2, overlayfs, loop devices, io_uring, BPF, Landlock and userfaultfd. Protections
against processor bugs are on, except one that only matters on Intel Skylake (call depth tracking).

Limits:

- The devices are a serial console, disks, and at most one each of network card, channel for the agent, and device for direct
  connections (vsock). There is no PCI,
  ACPI, USB or graphics.
- There is no NFS client, and kernel module signatures are not supported.
- `poweroff` stops the guest but does not end the `fastvm` process. Use `reboot` instead, which does.
- The guest kernel is always at the same address in memory (no KASLR), which makes attacks on the *guest* kernel easier.
- Disk operations run on the virtual processor that asked for them, so a slow disk holds up that processor.
- `fastvm` tells the kernel that its memory starts out as zeros (`memblock.prezeroed` on the kernel command line). Do not
  pass this option when you start the kernel with another hypervisor, unless that is true there as well.
