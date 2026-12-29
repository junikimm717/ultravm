#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare and compile the Linux kernel that runs inside the VMs. The Makefile calls this.
#
#   build-kernel.sh download BUILD   download Linux and check it
#   build-kernel.sh source BUILD     the same, then unpack and patch it into BUILD/linux
#   build-kernel.sh compile BUILD    configure and compile it into BUILD/vmlinux
#
# DOWNLOADS is the directory for the original archive (default: BUILD/dl), JOBS the number of
# parallel compilers (default: one per CPU).
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
command=$1
build=$(realpath "$2")
downloads=$(realpath -m "${DOWNLOADS:-$build/dl}")
jobs=${JOBS:-$(nproc)}
checksums=$root/release/sources.sha256
archive=$(awk '{ print $2 }' "$checksums")
options=$root/kernel/config
source=$build/linux
objects=$build/linux-build

# Variables given to our own make must not reach the one of the kernel.
unset MAKEFLAGS MFLAGS MAKEOVERRIDES MAKELEVEL

download() {
    local version=${archive#linux-}
    mkdir -p "$downloads"
    if [ ! -e "$downloads/$archive" ]; then
        echo "downloading $archive"
        curl -fL --no-progress-meter -o "$downloads/$archive.part" \
            "https://cdn.kernel.org/pub/linux/kernel/v${version%%.*}.x/$archive"
        mv "$downloads/$archive.part" "$downloads/$archive"
    fi
    if ! (cd "$downloads" && sha256sum -c --quiet "$checksums"); then
        echo "$downloads/$archive is damaged. Delete it and try again." >&2
        exit 1
    fi
}

prepare_source() {
    local patch
    download
    # The unpacked files have the dates of the archive, so objects made from an earlier version of
    # a patched file could look newer than the file. Start over.
    rm -rf "$source" "$source.new" "$objects"
    mkdir -p "$source.new"
    tar -xf "$downloads/$archive" -C "$source.new" --strip-components=1
    for patch in "$root"/kernel/patches/*.patch; do
        patch -s -p1 -d "$source.new" <"$patch"
    done
    mv "$source.new" "$source"
}

# The kernel's own tools drop options silently if something that they depend on is missing.
check_options() {
    local line name missing=0
    while read -r line; do
        case $line in
            CONFIG_*)
                grep -qxF -- "$line" "$objects/.config" && continue
                ;;
            '# CONFIG_'*' is not set')
                name=${line#\# }
                grep -q "^${name%% *}=" "$objects/.config" || continue
                ;;
            *) continue ;;
        esac
        echo "kernel/config: has no effect: $line" >&2
        missing=1
    done <"$options"
    return $missing
}

compile() {
    mkdir -p "$objects"
    make -s -C "$source" O="$objects" x86_64_defconfig
    (cd "$objects" && KCONFIG_CONFIG=.config \
        "$source/scripts/kconfig/merge_config.sh" -m .config "$options" >/dev/null)
    make -s -C "$source" O="$objects" olddefconfig
    check_options
    make -s -C "$source" O="$objects" -j"$jobs" vmlinux
    strip -s -o "$build/vmlinux.new" "$objects/vmlinux"
    mv "$build/vmlinux.new" "$build/vmlinux"
}

case $command in
    download) download ;;
    source) prepare_source ;;
    compile) compile ;;
    *)
        echo "build-kernel.sh: unknown command $command" >&2
        exit 2
        ;;
esac
