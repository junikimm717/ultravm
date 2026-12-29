#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Fills the disk of a kept VM on a computer that has only little space. For tests/growth.py, which
# runs this in a mount namespace.
#
#   small-home.sh PROGRAMS SIZE_MIB     prints what the VM said, and how many MiB are left
#
# IMAGE_DISK is the disk of the image, SMALL_HOME an unused path for the small file system.
set -euo pipefail

fvm=$1/fvm
mkdir "$SMALL_HOME"
mount -t tmpfs -o "size=$2M" small "$SMALL_HOME"
export FVM_HOME=$SMALL_HOME XDG_RUNTIME_DIR=$SMALL_HOME/run
mkdir -m 700 "$XDG_RUNTIME_DIR"
mkdir "$FVM_HOME/images"
cp --sparse=always "$IMAGE_DISK" "$FVM_HOME/images/small.ext4"
cp "${IMAGE_DISK%.ext4}.recipe" "$FVM_HOME/images/small.recipe"
"$fvm" start --keep small vm >&2
"$fvm" exec -t 30 vm -- sh -c '
    cat /dev/zero >/root/big 2>/dev/null && exit 1
    sync
    dmesg | grep -i "i/o error" && exit 1
    echo full'
df -m --output=avail "$SMALL_HOME" | tail -1
"$fvm" stop vm >&2
