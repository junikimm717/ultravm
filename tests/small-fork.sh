#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Forks a VM on a computer whose disk is full, and again when it is not. For tests/branches.py,
# which runs this in a mount namespace.
#
#   small-fork.sh PROGRAMS     prints the status of both, and what the VM or its branch has then
#
# IMAGE_DISK is the disk of the image, SMALL_HOME an unused path for the small file system.
set -euo pipefail

fvm=$1/fvm
mkdir "$SMALL_HOME"
mount -t tmpfs -o size=1200M small "$SMALL_HOME"
export FVM_HOME=$SMALL_HOME XDG_RUNTIME_DIR=$SMALL_HOME/run
mkdir -m 700 "$XDG_RUNTIME_DIR"
mkdir "$FVM_HOME/images"
cp --sparse=always "$IMAGE_DISK" "$FVM_HOME/images/small.ext4"
cp "${IMAGE_DISK%.ext4}.recipe" "$FVM_HOME/images/small.recipe"

"$fvm" start small vm >&2
"$fvm" exec vm -- sh -c '
    head -c 60M /dev/urandom >/dev/shm/data
    head -c 3M /dev/urandom >/root/data
    sync
    sha256sum /dev/shm/data /root/data >/dev/shm/sum'
# The second file has to come from the disk
check='echo 3 >/proc/sys/vm/drop_caches; sha256sum --quiet -c /dev/shm/sum && echo good'
free=$(df -m --output=avail "$SMALL_HOME" | tail -1)
fallocate -l "$((free - 20))M" "$SMALL_HOME/filling"
"$fvm" fork vm branch >&2 && status=0 || status=$?
echo "$status $("$fvm" exec vm -- sh -c "$check")"
rm "$SMALL_HOME/filling"
"$fvm" fork vm branch >&2 && status=0 || status=$?
echo "$status $("$fvm" exec branch -- sh -c "$check")"
"$fvm" stop vm
"$fvm" stop branch
