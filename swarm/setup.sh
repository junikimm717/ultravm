#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The part of "ultravm setup" that runs on the other machine. setup.go sends it over ssh and says
# which of the functions at the end to call. If one fails, the last line on stderr says why.
set -euo pipefail

PATH=$HOME/.local/bin:$PATH # as for "ultravm connect"
cache=${XDG_CACHE_HOME:-$HOME/.cache}/ultravm

die() {
    echo "$*" >&2
    exit 1
}

# Where ultravm is installed, or nothing
installation() {
    local program
    if program=$(command -v ultravm); then
        dirname "$(realpath "$program")"
    fi
}

# Workers use fvm for each job, so it may not change under them.
refuse_during_swarm() {
    local lock
    for lock in "$cache"/*/ultravm.lock; do
        if [ -e "$lock" ] && ! flock -n "$lock" true; then
            die "a swarm is running there, so nothing was changed. Try again when it has ended"
        fi
    done
}

# Goes to the disk, because /tmp is often in memory
make_work_directory() {
    mkdir -p "$cache"
    work=$(mktemp -d "$cache/setup-XXXXXX")
    trap 'rm -rf "$work"' EXIT
}

# Prints a checksum of all installed files, the same as checksumOf() in setup.go.
print_checksum() {
    local directory
    [ "$(uname -sm)" = "Linux x86_64" ] || die "fvm needs Linux on x86-64, not $(uname -sm)"
    directory=$(installation)
    if [ -n "$directory" ]; then
        cd "$directory"
        find . -type f ! -path ./apparmor-profile -print0 | LC_ALL=C sort -z |
            xargs -0 sha256sum | sha256sum | cut -d ' ' -f 1
    fi
}

# Gets the archive of a release on stdin.
install_release() {
    refuse_during_swarm
    make_work_directory
    tar -xzf - -C "$work"
    bash "$work/install.sh" >/dev/null
}

print_missing() {
    local directory
    directory=$(installation)
    bash "$directory/install.sh" --check --libdir="$(dirname "$directory")"
}

# Prints nothing if there is no such image.
print_image_id() {
    local images
    images=$(fvm image ls | cut -f 1)
    if grep -qxF -- "$1" <<<"$images"; then
        fvm image id "$1"
    fi
}

# name_image ID NAME. Prints nothing if there is no image with that ID.
name_image() {
    if fvm image name "$1" "$2" 2>/dev/null; then
        echo "done"
    fi
}

# import_image NAME SHA256, with the exported image on stdin
import_image() {
    make_work_directory
    cat >"$work/image"
    fvm image import "$1" "$work/image" "$2"
}

# Prints how many jobs run there at once.
try_image() {
    fvm run -t 60 "$1" -- true
    nproc
}

"$@"
