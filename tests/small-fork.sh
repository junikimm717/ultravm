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

# This file system is in memory, where a VM needs space even to read an empty part of a file, and
# dies if there is none. So its files must not have empty parts where it may look.
fill_holes() {
    python3 - "$1" <<'EOF'
import os, sys
CHUNK = 2 << 20 # a VM only uses the file for chunks that have some data
with open(sys.argv[1], "r+b") as file:
    position, size = 0, os.path.getsize(file.name)
    while position < size:
        try:
            start = os.lseek(file.fileno(), position, os.SEEK_DATA) // CHUNK * CHUNK
        except OSError: # no data behind this
            break
        content = os.pread(file.fileno(), CHUNK, start)
        position = start + os.pwrite(file.fileno(), content, start)
EOF
}

mkdir "$SMALL_HOME"
mount -t tmpfs -o size=1500M small "$SMALL_HOME"
export FVM_HOME=$SMALL_HOME XDG_RUNTIME_DIR=$SMALL_HOME/run
mkdir -m 700 "$XDG_RUNTIME_DIR"
mkdir "$FVM_HOME/images"
cp --sparse=never "$IMAGE_DISK" "$FVM_HOME/images/small.ext4"
cp "${IMAGE_DISK%.ext4}.recipe" "$FVM_HOME/images/small.recipe"

"$fvm" run small -- true >&2 # makes the snapshot
fill_holes "$FVM_HOME"/images/*.snap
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
