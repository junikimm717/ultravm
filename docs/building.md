# Building and releasing

For people who build from source, or publish a release.

## For yourself

    make                  # builds everything into build/, with your compiler; use it as build/fvm
    make web              # also builds the web server, which needs Go 1.24 or newer
    make install          # installs it for your user
    make test             # runs real VMs, takes about a minute
    make clean

The first build downloads the source of Linux, checks it, applies [our patches](../kernel/patches/) and compiles it. The tests
need `/dev/kvm`, `passt` and internet access. `make help` lists all targets.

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

They have not run on GitHub yet.
