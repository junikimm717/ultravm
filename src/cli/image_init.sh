#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Runs as process 1 in the VMs that prepare an image. The kernel's command line says what to do:
#   fvm.unpack   copy the base image, which is in memory, to the disk
#   fvm.setup    run the setup.sh of the recipe, whose directory is an archive on the second disk
#   otherwise    run warm.sh, and continue inside the agent, which takes the snapshot
set -eu

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export LANG=C.UTF-8

power_off() {
    # The console sends its output in the background, and the reset would cut off our last line.
    # Changing a setting of the terminal waits until everything has been sent.
    stty -echo 2>/dev/null || sleep 1
    echo b >/proc/sysrq-trigger
    sleep 9 # process 1 must not end before the reset happens
}
trap power_off EXIT # also after an error, whose message is then the last one on the console

unpack() {
    mkdir -p /dev /mnt /fastvm/base
    # Shows the base image without what is mounted in it. The cp of small systems such as Alpine
    # has no option to skip that.
    mount -o bind / /fastvm/base
    mount -t devtmpfs dev /dev
    mount -t ext4 /dev/vda /mnt
    cp -a /fastvm/base/. /mnt/
    rm -f /mnt/init
    rmdir /mnt/fastvm/base
    umount /mnt
    echo "fvm-unpack: ok"
}

mount_system_directories() {
    mount -t sysfs sys /sys
    mkdir -p /dev/pts /dev/shm /work
    mount -t devpts devpts /dev/pts
    mount -t tmpfs tmpfs /dev/shm
    mount -t tmpfs tmpfs /run
    mount -t tmpfs tmpfs /tmp
    # The kernel has asked for an address by DHCP, and shows here which name servers it was given.
    grep -s ^nameserver /proc/net/pnp >/etc/resolv.conf || true
}

run_setup() {
    status=0
    mkdir /fastvm/recipe
    cd /fastvm/recipe
    tar -xf /dev/vdb
    sh -e setup.sh || status=$?
    cd /
    rm -rf /fastvm/recipe
    sync
    mount -o remount,ro / 2>/dev/null || true
    echo "fvm-setup: $status"
}

become_agent() {
    # Files that this reads and programs that it leaves running are part of the snapshot.
    if [ -e /fastvm/warm ]; then
        sh /fastvm/warm >/dev/null 2>&1 || true
    fi
    sleep 1 # let the system come to rest
    cd /
    exec /fastvm/agent snapshot
}

mkdir -p /proc
mount -t proc proc /proc
case "$(cat /proc/cmdline)" in
    *fvm.unpack*)
        unpack
        ;;
    *fvm.setup*)
        mount_system_directories
        run_setup
        ;;
    *)
        mount_system_directories
        become_agent
        ;;
esac
