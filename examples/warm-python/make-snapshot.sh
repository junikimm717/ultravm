#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Make a snapshot of a VM in which app.py is already warmed up.
#
#   make-snapshot.sh BASE.ext4 OUTPUT
#
# BASE.ext4 is the disk of a Debian image made by "fvm image build". It is copied, not changed.
# The results are OUTPUT.ext4 and OUTPUT.snap. The snapshot needs the disk, so keep both, and do
# not change the disk.
# FVM_LIB is the directory with fastvm and vmlinux (default: build/ of this repository).
set -euo pipefail

if [ $# != 2 ]; then
    echo "usage: make-snapshot.sh BASE.ext4 OUTPUT" >&2
    exit 2
fi
base=$1
disk=$2.ext4
snapshot=$2.snap
here=$(cd "$(dirname "$0")" && pwd)
lib=${FVM_LIB:-$(cd "$here/../.." && pwd)/build}
kernel_arguments="console=ttyS0 quiet reboot=t panic=-1 root=/dev/vda rw init=/example/init.sh"
log=$(mktemp)
trap 'rm -f "$log"' EXIT

copy_disk() {
    rm -f "$disk" "$snapshot"
    cp --reflink=auto "$base" "$disk"
    chmod u+w "$disk"
    # The disk was in use when its own snapshot was taken, so there are unfinished changes on it.
    # e2fsck completes them, and says with status 1 that it did.
    e2fsck -fy "$disk" >/dev/null 2>&1 || [ $? = 1 ]
}

# Write our files into the file system on the disk. This way nothing has to be mounted, which
# would need root.
add_files() {
    local file
    {
        echo "mkdir /example"
        echo "cd /example"
        for file in init.sh setup.sh app.py; do
            echo "write $here/$file $file"
            echo "sif $file mode 0100755"
        done
    } | debugfs -w -f - "$disk" >/dev/null 2>&1
}

# run_vm EXTRA_KERNEL_ARGUMENTS FASTVM_OPTIONS...
run_vm() {
    local extra=$1
    shift
    "$lib/fastvm" -m 1024 -p 2 "$@" -k "$lib/vmlinux" -d "$disk" \
        -a "$kernel_arguments $extra" </dev/null
}

copy_disk
add_files

echo "running setup.sh"
run_vm "ip=dhcp example.setup" -n user 2>&1 | tee "$log"
if ! grep -q "setup finished" "$log"; then
    echo "make-snapshot.sh: setup.sh failed, see above" >&2
    exit 1
fi

echo "starting app.py"
run_vm "" -s "$snapshot"
if [ ! -e "$snapshot" ]; then
    echo "make-snapshot.sh: app.py ended before it took a snapshot, see above" >&2
    exit 1
fi
chmod a-w "$disk"
echo "done. Start a VM with: $lib/fastvm -r $snapshot"
