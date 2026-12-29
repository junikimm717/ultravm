#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install fvm into ~/.local, or into $PREFIX. Does not need root.
# To uninstall: rm -r ~/.local/lib/fvm ~/.local/bin/fvm*. Images are in ~/.local/share/fvm.
set -euo pipefail

cd "$(dirname "$0")"
prefix=${PREFIX:-$HOME/.local}
target=$prefix/lib/fvm

note() {
    echo "  note: $*"
}

have() {
    command -v "$1" >/dev/null || [ -x "/usr/sbin/$1" ] || [ -x "/sbin/$1" ]
}

# Copy first and then rename, so that an interrupted copy does not break an installed version.
install_files() {
    sha256sum -c --quiet SHA256SUMS
    mkdir -p "$prefix/bin" "$prefix/lib"
    rm -rf "$target.new" "$target.old"
    cp -R lib "$target.new"
    cp -R LICENSE README.md images "$target.new/"
    if [ -e "$target" ]; then
        mv "$target" "$target.old"
    fi
    mv "$target.new" "$target"
    rm -rf "$target.old"
    ln -sf ../lib/fvm/fvm "$prefix/bin/fvm"
    if [ -e "$target/fvm-web" ]; then
        ln -sf ../lib/fvm/fvm-web "$prefix/bin/fvm-web"
    fi
}

check_system() {
    local tool
    if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
        note "no access to /dev/kvm. If it exists: sudo usermod -aG kvm $(id -un)," \
            "then log in again"
    fi
    if ! have passt; then
        note "passt is not installed. It is needed for network access and for building images"
    fi
    if ! unshare -Urn true 2>/dev/null; then
        note "unprivileged user namespaces are not available. Set FVM_SANDBOX=no-userns"
    fi
    for tool in python3 zstd mke2fs e2fsck debugfs e2image; do
        have "$tool" || note "$tool is not installed. 'fvm image' needs it"
    done
    case ":$PATH:" in
        *":$prefix/bin:"*) ;;
        *) note "$prefix/bin is not in your PATH" ;;
    esac
}

install_files
echo "installed fvm $(cat lib/VERSION) in $prefix"
check_system
