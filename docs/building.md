# Building and releasing

For people who build from source, or publish a release.

## For yourself

On Debian 13, this installs what the build needs:

    sudo apt install git curl make gcc libc6-dev flex bison bc cpio file perl patch xz-utils zstd \
        libelf-dev libssl-dev golang-go python3 passt e2fsprogs

Then, in a clone of this repository:

    make                  # builds everything into build/, with your compiler; use it as build/fvm
    make web              # also builds the web server, which needs Go 1.24 or newer
    make swarm            # also builds ultravm, which needs Go as well
    make install          # installs it for your user, in ~/.local
    make test             # runs real VMs, takes about 20 seconds
    make clean

The first build downloads the source of Linux, checks it, applies [our patches](../kernel/patches/) and compiles it. The tests
need `/dev/kvm`, `passt` and internet access. `make help` lists all targets.

### Other directories

    make install PREFIX=/opt/fvm                    # /opt/fvm/bin and /opt/fvm/lib/fvm
    make install PREFIX=/usr LIBDIR=/usr/libexec    # the commands in /usr/bin, the rest in /usr/libexec/fvm
    make install PREFIX=/usr DESTDIR=./package      # for a package: ./package/usr/bin and so on
    make uninstall PREFIX=/opt/fvm                  # with the same directories as before

You can move an installation later, as long as `bin` and `lib` stay together. For directories that need root, run `make`,
`make web` and `make swarm` first as yourself. The `install.sh` of a release takes the same as options, such as `--prefix=/opt/fvm`.

## For others

    make release          # dist/fvm-VERSION-x86_64.tar.zst
    make release-check    # builds twice from scratch; both must be identical, bit for bit

This runs in a container, so it needs `podman` or `docker`. Everything that goes in is pinned: the container by checksum, its
Debian packages by date, the Linux source by checksum. The compilation itself has no network access. So anyone can build a
release again and compare. The programs in it are static and do not depend on libraries of the host. The archive is this
repository plus the finished programs in `lib/`; only the original Linux archive is left out, and named by checksum.

This is about programs. [Images](images.md#get-the-same-image-again) are pinned too, but not identical bit for bit.

## On GitHub

All workflows are started by hand, under Actions, "Run workflow":

| Workflow | What it does | Needs KVM |
|---|---|---|
| Build | Makes a release, by default twice to compare. Can also create a draft release | no |
| Test | Tests the result of a Build run in real VMs, and can fuzz the device code | yes |
| Image | Builds and exports an image with the result of a Build run | yes |
| Lint | Checks formatting, file locations, licences and links | no |

Build and Lint take about 17 minutes and one minute. Test needs a runner with a new `passt`, such as `ubuntu-26.04`.
