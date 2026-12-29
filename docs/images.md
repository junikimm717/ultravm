# Images

For anyone who needs other tools in their VMs than the ones that come with `dev`, or wants to share an image.

## Write a recipe

An image is described by a directory with up to three files. Only `recipe` is required. [`images/dev/`](../images/dev/) is a complete example.

`recipe` says what to start from and how big the VM is:

    base   = debian:12  # or python:3.13, ghcr.io/..., as for docker
    size   = 4G         # disk, default 8G. Takes only the space that is used
    memory = 2048       # MiB, default 4096
    cpus   = 2          # default 4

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

## Build and use it

    fvm image build numbers ./numbers
    fvm run numbers -- python3 -c 'import numpy; print(numpy.arange(10).sum())'

Building needs `passt`. The VM always runs with the memory and processors from the recipe. To change them, build again.

## Share it

    fvm image export numbers numbers.fvmimg           # prints a checksum to pass along
    fvm image import numbers numbers.fvmimg CHECKSUM  # on the other computer; also takes an https:// address

Without a checksum, `import` prints the one it found and goes on. The file works on any x86-64 computer. The snapshot is not
part of it: `fvm` makes one on each computer, in a few seconds, and again whenever the processor or the version of `fvm`
changes. [Why](how-it-works.md#images-and-snapshots). If `passt` is missing at that moment, the VMs have no network card and
`-n user` does not work. Install it, then make the snapshot again.

## Manage them

    fvm image ls
    fvm image snap numbers                            # make the snapshot again
    fvm image rm numbers
    fvm image clean                                   # delete downloads that are only needed to build again

Images are stored in `~/.local/share/fvm`, or in `$FVM_HOME` if that is set.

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
