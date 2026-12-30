# Images

For anyone who needs other tools in their VMs than the ones that come with `dev`, or wants to share an image.

## Write a recipe

An image is described by a directory with up to three files. Only `recipe` is required. [`images/dev/`](../images/dev/) is a complete example.

`recipe` says what to start from and how big the VM is:

    base    = debian:12  # or python:3.13, ghcr.io/..., as for docker
    size    = 4G         # disk, default 8G. Takes only the space that is used
    memory  = 2048       # MiB, default 4096
    cpus    = 2          # default 4
    typical = python3 -c 'import numpy'   # what its VMs often run first

The base is a container image from any registry that allows downloads without login. It needs a shell and the
usual basic commands, such as `mount`, `cp` and `tar`. Debian and Alpine are tested.

`setup.sh` runs once, as root, inside a VM with internet access. If a command in it fails, the build stops:

    apt-get update -qq
    apt-get install -y -qq --no-install-recommends python3 python3-numpy >/dev/null

It runs in a copy of the recipe's directory. So it can use other files that you put there, for example with
`pip install -r requirements.txt`. The copy is deleted at the end. Give the recipe a directory of its own: everything in it is
copied, and the packages that you install could read it.

`warm.sh` is optional. It runs right before each snapshot. Programs that run here are already in memory in every VM, and
start faster:

    python3 -c 'import numpy'

`typical` is optional, too. `fvm` runs this command once in a copy of the finished image, together with a shell, and records which
memory it uses in its first second. Every VM then loads that at once, before it runs. Use it if most VMs of an image begin in the same way,
for example by starting Python with certain modules. [In one case](performance.md#loading-memory-at-once), this took 58 instead of 74 ms. But every VM
then needs more memory, and other commands start a little later. The changes that the command makes are lost.

## Start services at boot

There is no systemd. Before the snapshot is taken, the VM starts what a Debian system without it would:

- the services in `/etc/rc2.d`. Packages such as `redis-server` put themselves there; `update-rc.d NAME enable` does it by hand.
  Each one has 60 seconds
- `/etc/rc.local`, if you create it and make it executable. After 5 seconds the VM goes on without waiting for it, so it may
  be a server that runs in the foreground

They are then already running in every VM, from its first moment. Their messages are in `/var/log/fvm-boot.log`. There is no
internet access at that point, and all VMs start with the same state of these programs, so a service must not keep random
numbers for later, such as session keys that it made at the start.

## Build and use it

    fvm image build numbers ./numbers
    fvm run numbers -- python3 -c 'import numpy; print(numpy.arange(10).sum())'

Building needs `passt`. The VM always runs with the memory and processors from the recipe. To change them, build again.

## Make one from a running VM

    fvm start -n user dev builder       # with internet
    fvm exec builder -- ...             # install and set up, as long as you like
    fvm save builder ready              # the image "ready"; the VM goes on running
    fvm run ready -- ...                # without internet, because there is no -n

This is good for trying things out, and for handing over: somebody, or an AI agent, prepares a VM with many permissions,
and others work in copies with few. Network, time limit (`-t`) and disk writes (`-q`) are chosen for each VM when it starts, and
nothing in the VM can change them.

What is on the disk comes along, also passwords and keys that somebody has left there. Running programs do not, nor do files
in `/tmp`, `/run` and `/dev/shm`. The image is booted once, and starts its services as described above. Whatever the first user
has planted is in there, too: the copies are locked in, but do not take their results for honest.

`fvm save builder dev` gives the name `dev` to the new image, for example to repair something. New VMs then have the change, and those
that are running go on with the old disk. If it was a mistake, `fvm image undo dev` goes back. The recipe's `setup.sh` does not know about it, so change that as well, or the
next build brings the old state back.

A recipe is better for the long run, because it shows what is in the image and can be repeated.

## Share it

    fvm image export numbers numbers.fvmimg           # prints a checksum to pass along
    fvm image import numbers numbers.fvmimg CHECKSUM  # on the other computer; also takes an https:// address

Without a checksum, `import` prints the one it found and goes on. The file works on any x86-64 computer. The snapshot is not
part of it: `fvm` makes one on each computer, in a few seconds, and again whenever the processor or the version of `fvm`
changes. [Why](how-it-works.md#images-and-snapshots).

The image keeps its ID, so `fvm image id numbers` prints the same on both computers. If you have `ssh` access to the other computers, [`ultravm setup`](swarms.md#on-several-machines) installs `fvm` and copies the image for you.

## Manage them

    fvm image ls
    fvm image undo numbers                            # go back to the previous image; again, to undo that
    fvm image name numbers stable                     # a second name for the same image, without a copy
    fvm image snap numbers                            # make the snapshot again
    fvm image rm numbers
    fvm image clean                                   # delete downloads that are only needed to build again

**Names and IDs.** An image never changes, and has an ID, such as `9c84cac2cf02`. A name only says which image it means at the
moment. Building, saving or importing makes a new image, and the name moves to it once a VM has started from it. If that
fails, the name stays where it was. You never need the ID, but every command takes it in place of a name.

Two builds of the same recipe have different IDs. The ID says that something is a copy of the same image, not that the content is equal.

**What is deleted when.** Each name keeps its current and its previous image. Older ones are deleted, except while a VM or a
[swarm](swarms.md) uses them, or if they have another name. The previous one only takes the space of its disk, not of a snapshot. To
free that as well: `fvm image clean --previous`.

Images are stored in `~/.local/share/fvm`, or in `$FVM_HOME` if that is set. The disks of VMs from `fvm start --keep` are there, too.
Such a VM does not need its image any more, and does not change when you build that again.

**In a project.** After `fvm init`, a directory keeps its own images, in `.fvm`. This holds for all commands that run there or
below. Git ignores it, `fvm run -i` does not copy it, and when you delete it, everything is gone. `fvm` refuses a `.fvm` with
images that came from somewhere else, for example with a repository, because [images have to be trusted](security.md#what-we-assume).

If a build is stopped, its VM ends as well. Unfinished files are deleted, at the latest by the next command that
changes an image.

## Keep secrets out

Whoever has an image or a snapshot has everything in it: passwords, tokens, private keys, also ones that `setup.sh` created
or only had in memory. Give secrets to a VM when you use it, for example with `fvm exec -e TOKEN=...`, and remember that the
code in the VM can then read them.

Deleted files are not exported, but do not rely on that for secrets.

## Get the same image again

A recipe gives the same packages every time only if you pin them:

- the base has to be given by checksum, like `docker.io/library/debian@sha256:...`. Every download is checked against it. If you
  use a tag such as `debian:12`, `fvm image build` prints the checksum that it stands for today
- [`images/dev/setup.sh`](../images/dev/setup.sh) installs from Debian's archive as it was on a fixed date

The disk itself still differs from build to build, for example in timestamps. So when others need exactly your image, send
them the exported file and its checksum.
