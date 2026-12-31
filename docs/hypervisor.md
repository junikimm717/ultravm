# Using the hypervisor directly

For people who want to boot their own disk, or take a snapshot of their own program. To just run commands in a VM, use `fvm`
instead: it does all of this for you.

`fastvm` is one program that runs one virtual machine. It needs no privileges besides access to `/dev/kvm`. After `make`, it
is in `build/`, together with the kernel. An installed copy is in `~/.local/lib/fvm/`, or below the `--prefix` that you chose.

## Boot a disk

    build/fastvm -p 4 -m 2048 -k build/vmlinux -d disk.ext4 \
        -a "console=ttyS0 quiet reboot=t panic=-1 root=/dev/vda rw"

This connects your terminal to the VM's console. Ctrl-A, then X quits; so does `reboot` in the VM. `poweroff` does not end the
process. `disk.ext4` is a file with an ext4 file system, without partitions. **The VM writes to it**, unless you add `,cow`.

| Option | |
|---|---|
| `-k FILE` | The kernel, an uncompressed `vmlinux` for x86-64 |
| `-a TEXT` | The kernel's command line. `panic=-1` ends the VM when the kernel crashes, instead of leaving it hanging |
| `-i FILE` | An initial file system (initrd) |
| `-m MIB`, `-p CPUS` | Memory (512) and number of processors (1) |
| `-d FILE` | A disk. May be repeated. `,ro` makes it read-only; `,cow` keeps changes in memory and forgets them at the end. Without either, the file is locked, and no other VM can write to it. With `-r`: use this file instead of the one that the snapshot names, and with `,rw` also write to it. That is only safe once: afterwards the snapshot does not fit any more |
| `-q MIB` | How much may be written to such temporary disks (4096) |
| `-g MIB` | Let the first disk grow up to this size when its ext4 file system is full, if the VM writes to its file and the computer has space. Needs our kernel. Without `-g`, it stays as it is |
| `-n KIND` | Network, see below. None by default |
| `-x CHANNEL` | A direct connection to a program in the VM, which opens `/dev/vport1p1`, keeps it open, and reads nothing until a client is connected. `listen:PATH` creates a Unix socket for clients, `fd:N` and `listenfd:N` use one that is already open, `none` only prepares it for a later snapshot |
| `-V SOCKET` | Direct connections to a program in the VM that listens on port 1024 of its vsock, a kind of connection between a VM and its host. Each client of the Unix socket gets one, up to 64 at a time. `listenfd:N` or `listen:PATH`; Only `none` together with `-s`, for later use in the copies. The VM cannot open connections |
| `-l FD` | Keep this open file descriptor until the VM has ended. With a lock on it, others can tell that the VM is there. `fvm` uses it to [count VMs](many-vms.md#how-it-works), and to keep images that are in use. Can be given twice |
| `-s FILE` | Allow the guest to save a snapshot there |
| `-r FILE` | Start from a snapshot. Not together with `-k`, `-i`, `-a` or `-s` |
| `-r FILE -L OLDER` | The snapshot only has what has changed since `OLDER`. Repeat `-L` for all files that it is based on, the oldest first. Then `-d` is needed, too |
| `-F listenfd:N` | With `-r`: let other programs save the VM while it runs, through this listening socket. [`fork_control.h`](../src/vmm/fork_control.h) describes how. `fvm` does all this for you |
| `-r FILE -W MS` | Record in the snapshot which memory the VM uses in its first MS milliseconds, and end. The VM has to run at least that long. Later copies [load it at once](performance.md#loading-memory-at-once), which makes them start faster |
| `-c N` | Bind the virtual processors to the host's processors N, N+1, and so on |
| `-S MODE` | The [sandbox](security.md#the-sandbox): `on` (default), `no-userns` or `off` |
| `-v` | Print a timeline and statistics at the end |
| `-P USEC:FILE` | Record what the guest kernel is doing every USEC microseconds. `bench/symprof.py` makes it readable |

## Network

| `-n` | What it connects to |
|---|---|
| `user` | The internet, through `passt`, which `fastvm` starts. [Private addresses are blocked](security.md#network) |
| `tap:NAME` | An existing virtual network interface of the host, made with `sudo ip tuntap add NAME mode tap user $USER` |
| `unix:PATH` | The socket of a `passt` that you started, with the rules you gave it |
| `fd:N` | A stream socket or tap interface (opened with `IFF_VNET_HDR`) that the calling program has already opened |

Only `user` is filtered. The guest gets its address by DHCP, for example with `ip=dhcp` on the kernel's command line. Options
are added with commas, as in `-n user,fwd=8080:80,dns=off`:

- `fwd=[ADDRESS/]HOSTPORT:GUESTPORT` forwards a TCP port, on `127.0.0.1` unless you give an address. May be repeated
- `dns=off`, `lan` (also private networks and IPv6) and `host-loopback` (also the host's own `127.0.0.1`) change what the
  guest can reach. These and `fwd` are only for `user`
- `mac=` and `mtu=` set the network card's address and packet size. Leave the size at 1500 with `passt`: larger is slower
- `offload=off`, for `tap:`, makes the guest compute checksums and split large packets itself

## A snapshot of your own program

Start your program in a VM, let it load everything it needs, and save the VM. Every VM started from the snapshot then
continues in your program, right after that point. [`examples/warm-python/`](../examples/warm-python/) does this with Python
and numpy: `make-snapshot.sh BASE.ext4 OUTPUT` takes a disk with Debian and makes `OUTPUT.ext4` and `OUTPUT.snap`.

1. Start the VM with `-s FILE`. Add `-n` if the copies will need a network: they can only have one if this VM does.
2. When your program is ready, let it, as root, write `1` to `/sys/kernel/fastvm/snapshot`. The VM is saved and ends.
3. Start copies with `build/fastvm -r FILE`. In each of them, that write returns and the program goes on.

In a shell script, this is all it takes:

    echo 1 > /sys/kernel/fastvm/snapshot
    echo "this runs in every copy"

### What your program must do afterwards

Every copy has the same memory. The kernel's random numbers and clock are taken care of before your program continues, but not
what your program holds itself:

- **Random numbers.** Generators inside the program continue with the same numbers in every copy. Seed them again: in Python
  `random.seed()`, for numpy make a new `default_rng()`. Anything made earlier and meant to be unique is the same everywhere.
- **Secrets.** Load keys and tokens after the snapshot. Otherwise they are in the file, and in every copy.
- **Connections.** Network connections do not survive. Open them after the snapshot.

### Rules for the files

- The snapshot needs its disks, unchanged: `fastvm` refuses if the size or modification time differ. Use `-d` with `-r` if a
  disk has moved. While the snapshot is taken, disks cannot be `,cow`; in the copies they are unless you use `-d FILE,rw`.
- Do not overwrite or truncate the snapshot or its disks while copies run.
- A snapshot only works with the same build of `fastvm`, on the same processor model and clock frequency.
- It contains the VM's memory, so keep it as private as what was in there. Only start snapshots you trust.

### Network in copies

It is off unless you give `-n` when you start the copy, even if the original had one. The same goes for `-x` and `-V`. All copies have the same hardware (MAC)
address. This only matters if you connect several to one network with `tap:`. `mac=` and `mtu=` cannot be changed for a copy. A
snapshot taken with a `tap:` needs a `tap:` again, unless it was taken with `offload=off`.
