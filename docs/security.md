# Security

For people deciding whether to trust this with hostile code, and for contributors changing `src/vmm/`.

## What we assume

The attacker controls everything inside the VM, including its kernel. The goal is that this gives them nothing on the host:
no files, no other processes, no network beyond what you allowed.

Trusted are the host's Linux with KVM, `passt`, and the guest kernel file. **Snapshots** are checked when they are loaded, but only use
those that this computer has made: they name the files to open as disks, unless `fastvm` is told with `-d`, as `fvm` does.
`fvm image import` never takes one from others.

The disk of an image may contain anything, also a manipulated file system, for example after `fvm save`. It is only used inside
VMs. The exception is `fvm image export`, which reads it with `e2fsck` and `e2image` on the host, so do not export images that you
do not trust. And of course the programs in an image can lie to whoever uses it: pass the checksum to `fvm image import`.

While an image is booted to take its snapshot, its services run without any network connection.

A repository could bring a directory `.fvm` with images along. `fvm` only uses one that `fvm init` has made on this computer: it
contains a secret that is also in `~/.config/fvm`. It is not copied into VMs with `-i` or `fvm cp`. Keep it to yourself.

There has been no independent review, and nearly everything was tested on two computers with AMD processors. The tests in
`tests/run.py` also ran on Intel once, in rented machines at AWS with Ubuntu 26.04, except for one that needs more memory than
those had. The fuzzer and the tests of the filters never ran on Intel.

## What code in a VM can use

| | |
|---|---|
| Files | The image and what you copy in. Changes are lost when the VM ends, unless you copy them out or use `--keep`. What you copy out has no size limit |
| Network | Nothing. With `--allow NAME`: that server. With `-n user`: public IPv4 addresses and name lookups |
| Memory and CPUs | What the image specifies: 4 GB and 4 CPUs for `dev` |
| Disk writes | 4 GB (`-q` changes this), kept in your computer's memory, so a `dev` VM can take up to 8 GB of it. With `--keep`: a file on your disk, until that is nearly full or the limit from `-q` is reached |
| Time | Unlimited, unless you give `-t` |

Processor time and network traffic are not limited, and the number of VMs only if you set [limits](many-vms.md#limits).

## The layers

1. **The virtual machine.** Guest code runs in the processor's virtualization mode and only sees the memory it was given.
   It cannot run virtual machines of its own, which keeps it away from a large and complicated part of KVM.
2. **Few devices.** The hypervisor, `fastvm`, has a console, disks, and optionally a network card, a channel to `fvm`, and
   [direct connections](#direct-connections). Everything the guest writes there is copied once and checked before use.
3. **A sandbox around the hypervisor.** This is for the case that an attacker finds a bug in `fastvm` and takes it over.
4. **The client.** `fvm` accepts from the guest what you asked for: output and an exit status, files (`cp`), a list of
   ports, or the content of its disk (`save`). It checks the form of each message, and does not look inside a disk. The [web terminal](web.md) runs
   several commands in a VM at once, and checks the messages for that in the same way. What it passes on to a visitor's
   browser, such as file names, is only shown as text.

### The sandbox

It is set up after `fastvm` has opened its files. The VM is only created inside of it, and the system call filter follows before the
guest runs its first instruction. If any step fails, the VM does not start. It costs about 0.7 ms.

| Step | Effect |
|---|---|
| Close files | Only the VM's own devices stay open, whatever the parent process left open |
| New, empty namespaces | No files, no network interfaces, and nothing of the host's to see or talk to |
| Drop all privileges | No capabilities, and no way to gain any |
| Landlock | A second lock on files and network, by another part of the kernel, where the host supports it |
| System call filter | Only the calls needed to run the VM: 10 without devices, about 20 with everything on. Any other call ends the process at once |
| No core dumps | A crash does not write the guest's memory to disk |

**What an attacker who has taken over `fastvm` can still do:** use up memory and CPU time, and use the VM's network
connection without the rules below, because those are applied by `fastvm` itself. With `-n user` that means your local
network and this computer's addresses, except for `127.0.0.1`. Without `-n` there is no connection to use.

There is no process ID namespace, so process IDs of the host are not hidden, but sending signals and debugging are blocked.

**Ubuntu** 24.04 and newer only let programs create namespaces that have an AppArmor profile, so at first no VM starts.
`install.sh` writes a profile for the place where you install `fastvm`, and prints the two commands that turn it on. It allows
this to `fastvm` and nothing else. But if you install into your home directory, any program of yours can replace `fastvm` and so
get the same right. To avoid that, install as root with `--prefix=/usr/local`.

Other hosts may forbid namespaces to everybody but root. If you cannot change that, set
`FVM_SANDBOX=no-userns`. This leaves out the namespaces and insists on Landlock instead. `FVM_SANDBOX=off` turns off the
whole sandbox. Do not use that with untrusted code.

`passt` runs outside of this sandbox, as your user, in one of its own.

## Memory that VMs share

All VMs of an image use the same copy of its snapshot in the host's memory. None of them can change what others see:

- `fastvm` opens the snapshot only for reading, and maps it privately. When a VM writes to a page, the processor stops it, and the host's
  Linux gives this VM a copy of its own.
- Each VM is a process of its own. They do not know of each other, and there is no program that all of them talk to. What they have in
  common is the host's Linux with KVM.

What they can still learn about each other:

- **Which shared memory others use.** Memory that is shared is also shared in the processor's caches. By measuring times, a hostile VM may find
  out which code or data of the image another one has just used. It cannot read that VM's own data this way, but some cryptographic
  programs give away their keys through what they use. `fvm` has no option to prevent this yet. If it matters to you, do not run VMs of
  different people from the same image at the same time.
- **What was in the image.** Everything in the memory of the VM that took the snapshot is in all others, so [keep secrets
  out](images.md#keep-secrets-out). Memory that was freed before is cleared, except for a few pages, but do not rely on that.

Faulty memory that changes when its neighbours are used a lot (Rowhammer) could break these rules, as it could those between any
programs.

A VM also tells the host which of its memory is free, and `fastvm` returns that to the host. It checks that this is the VM's own memory. A hostile
VM can only throw away what is in its own memory with that.

## Copies of a running VM

`fvm fork` and `fvm checkpoint` have `fastvm` write a file from which other VMs start. If a guest has broken out of its VM and taken over
its `fastvm`, that file can contain anything. It should not get more through its copies than it has:

- **The file does not say which other files belong to it.** `fvm` keeps its own record of that. When `fastvm` reports which older files are
  needed, `fvm` only accepts those that it has given to this VM before.
- **Everything in it is checked when it is loaded,** before anything uses it. That happens before the sandbox is complete, so this code is tested with
  damaged files (`make fuzz`). The copy gets the amount of memory and the number of processors that the first VM had, and never virtualization.
- **It cannot be changed later.** Copies read their memory from the file for as long as they run. So `fastvm` has to close it for
  writing, and `fvm` asks Linux whether that is true before it uses the file.
- **It cannot fill up your disk.** Linux limits its size to what the VM can have in memory and on its disk. But each fork and checkpoint takes space.

What remains:

- **A copy is as trustworthy as its original.** Whoever controls the original decides what runs in the copy. If you give the copy more
  permissions, such as `-n user`, you give them to the code that ran in the original.
- **Copies share secrets.** What was in the memory of the original is in all copies, and in the file: passwords, keys, and random numbers
  that running programs have already drawn.
- A VM from `fvm start` can be copied at any time, so its `fastvm` may use a few more system calls than that of `fvm run`: about 25.

## Network

Without `-n`, the VM is not connected to anything. With `-n user` it can reach public IPv4 addresses, and look up names. The
hypervisor inspects each packet before handing it to `passt`, and drops:

- new connections to private, local and multicast addresses (`10.x`, `192.168.x`, `127.x`, `169.254.x` and so on). This
  includes the addresses where cloud providers offer credentials
- new connections to any address of the host, also public ones
- IPv6, and everything else that is not IPv4

Some things to know:

- The host's addresses are read when the VM starts. A public address the host gets later is not blocked.
- If a router connects your network to the internet, its public address counts as public. Some routers let computers inside
  reach forwarded ports, or their own settings page, through that address. The guest could do that as well.
- Name lookups are answered by the host's name server. The guest can therefore look up names that only exist in your
  network, although it cannot connect to them, and it can leak data through lookups. `dns=off` turns them off.
- Ports forwarded with `fwd=` are only reachable from the host itself, unless you give another address.
- `lan` turns off the address rules and allows IPv6; the host's own `127.0.0.1` stays closed unless you add `host-loopback`.
- The other kinds of network, `tap:`, `unix:` and `fd:`, are **not** filtered.

## Allowed servers

With `--allow NAME`, the VM has no network. A process on the host, the gatekeeper, opens single connections for it
([how](how-it-works.md#reaching-only-some-servers)):

- It decides by the name and port that the VM asks for. Everything that the agent in the VM does can be faked by a guest, but only
  allowed names get through.
- It looks up the name itself, and only connects to IPv4 addresses on the internet: by the same list as `-n user`, and not to
  networks that the host is directly connected to. This holds for every connection, so a name cannot lead to your network later.
- Names that are not allowed are never looked up. So they cannot carry data out.
- It runs as your user, outside of the sandbox of `fastvm`. It gives up access to your files, except for reading `/etc`
  and what else is needed to look up names, and cannot start programs. This needs Landlock (Linux 5.13 or newer); without it, there is
  no such protection. Whoever took it over could still connect to anything your computer can reach, also in your network.

What this does **not** prevent:

- **Leaks through the allowed servers.** Whoever can upload something there, or read its logs, can receive data. `github.com` allows
  this to anybody with an account, for example.
- **Other sites of the same provider.** Many sites share the servers of companies such as Cloudflare. The gatekeeper does not look into the
  encrypted connection, so a guest may be able to ask such a server for another site than the one you allowed.
- **Allowed names that lead elsewhere.** Whoever owns the name decides which server on the internet that is.

## Direct connections

`fvm forward`, and all commands for VMs from `fvm start`, do not use the network. They go through a device that only connects the
host with the agent in the VM:

- Only the host opens connections. If the VM tries to, it is refused. This is also true with `--allow`.
- The hypervisor does not interpret what goes over them. It limits their number (64) and what waits in each (64 KiB), and ends a
  connection that breaks the rules, without touching the others.
- The device is there in every VM, but only those from `fvm start` have a socket on the host where clients can connect.
- Commands in the same VM are not protected from each other. For that, use a VM each.
- A forwarded port is on `127.0.0.1`, for everybody who is logged in to the computer. What answers there is the VM, so treat
  it like an untrusted web site. Browsers do not separate `localhost` ports from each other as well as different sites: cookies
  of one are sent to all.

## Files

- Changes to the disk are private to the VM and kept in host memory, up to a budget (`-q`, 4096 MiB). Beyond it, the guest
  gets I/O errors.
- With `fvm start --keep`, the VM writes to its own file instead, and nowhere else. It can make that file grow until only a tenth of
  your disk is free, or 10 GB of a big one. Set a limit with `-q`. Several such VMs do not know what the others were promised, so
  together they can use up the rest, too. The disk may be manipulated like any other, and is only used inside VMs.
- `fvm.toml` may come with a repository. It can only have directories copied into the VM that are below its own, also through symbolic
  links, and `fvm` does not use one that belongs to another user. But it does choose the image and the servers that the VM can reach.
- To copy a directory out of a VM, `fvm cp` receives an archive that the guest made, and unpacks it with the host's `tar`, always into a
  new directory. A single file only gets the name that you gave. The content can still be hostile: symbolic links that point elsewhere, build scripts, git hooks.
- Tab completion of `fvm cp NAME:PATH` puts file names from the VM on your command line. It only offers those without spaces or characters
  that could start a command.
- `fvm cp` has no size limit, so a guest can fill your disk with it. `-t` limits how long it takes.
- `ultravm --on` sends the input to other machines over `ssh`, and unpacks what comes back in the same way. Workers there listen on a
  Unix socket that only your user can open.
- Snapshots contain all of the guest's memory. Only your user can read them.

## How it is tested

| What | How | Command |
|---|---|---|
| Hostile guest | Generated input drives all device registers, queues and memory, and hostile network data comes from the other side, while tools watch for memory errors. In one mode a second processor changes the data at the same time | `make fuzz` |
| Would that find bugs? | 25 known bugs are planted one at a time, to see whether the fuzzer finds them | [`tests/fuzz/mutants.py`](../tests/fuzz/mutants.py) |
| Rules for direct connections | 16 checks of what must hold although nothing crashes otherwise, such as limits and separation. 17 broken versions must be noticed | `make test-policy` |
| System call filter | The real filter is evaluated for every 32-bit call number and every device command (ioctl) | `make test-policy` |
| Network rules | The real check runs for every IPv4 address, and for crafted packets. 7 weakened versions of the rules must be noticed | `make test-policy` |
| Damaged snapshots | Good files with a few numbers changed are loaded, thousands of times per second, while tools watch for memory errors, and each VM is checked for what it got. 10 broken versions of the checks must be noticed | `make fuzz`, `make test-policy` |
| Copies of a running VM | A program rewrites and checks its memory and files all the time while its VM is forked. A stand-in for a `fastvm` that was taken over names other files, or keeps the file open | `make test` |
| Allowed servers | Allowed and forbidden names, ports and addresses are tried from a VM, with real sites on the internet. The messages between the VM and the gatekeeper have not been tested with generated input | `make test` |
| Hypervisor taken over | A special build of `fastvm` tries 16 forbidden things, such as opening a file or starting a program, from two different threads. Each must end the process. With the system call filter off, the other layers have to stop a selection of them | `make test` and [`tests/sandbox/`](../tests/sandbox/) |
| Nothing runs before the sandbox | Threads must do nothing until `fastvm` releases them, which it does right after switching on the system call filter. The test covers the waiting, not the order in `main.c` | `make test` |
| Clients that crash | `fvm` is killed in the middle of transfers; the next command must not be affected | `make test` |
| Disks that are kept | VMs are ended hundreds of times at random moments while their disk grows. It has to work again each time, with everything that was synced | `make test-crash` |
| Copies of a VM | Many are started from one snapshot; their random numbers must all differ | `make test` |

## Known limits

- **KVM bugs and leaks through the processor's caches** are not covered by any of these layers. See also [what VMs
  share](#memory-that-vms-share).
- **A VM can keep you waiting.** It may hang, or never answer. Give `exec`, `cp` and `save` a time limit with `-t`.
- **Exit statuses are claims by the guest.** A command can itself end with 123, 124 or 125, or with 0 after a failure.
- **No limit on CPU time or network traffic.** Use the host's tools, such as cgroups, if you need one. The number of VMs and their
  memory are only limited if you [set limits](many-vms.md).
- **Output is passed on unchanged.** Do not send untrusted output straight to a terminal: it can contain control codes.
- **Data the guest can see can leave** if it has any network access.
