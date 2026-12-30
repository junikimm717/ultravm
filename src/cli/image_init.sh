#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Runs as process 1 in the VMs that prepare an image. The kernel's command line says what to do:
#   fvm.unpack   copy the base image, which is in memory, to the disk
#   fvm.setup    run the setup.sh of the recipe, whose directory is an archive on the second disk
#   otherwise    start services, run warm.sh, and continue as the agent, which takes the snapshot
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
    chmod 755 /mnt # what cp takes over from an initramfs is writable for everyone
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
    # Container images leave this to the program that runs them. Without it, nobody knows localhost.
    if [ ! -s /etc/hosts ]; then
        printf '127.0.0.1 localhost\n::1 localhost\n' >/etc/hosts
    fi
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
    printf '\nfvm-setup: %s\n' "$status" # what came before may not have ended its line
}

# What a system normally starts at boot: the services that packages like redis-server have
# registered (in the way of Debian), and a script for everything else.
start_services() {
    for service in /etc/rc2.d/S*; do
        if [ -x "$service" ]; then
            run_for_at_most 60 "$service" start
        fi
    done
    if [ -x /etc/rc.local ]; then
        run_for_at_most 5 /etc/rc.local
    fi
}

# After that time we go on without it. It keeps running, because it may be a server.
run_for_at_most() {
    seconds=$1
    shift
    "$@" </dev/null >>/var/log/fvm-boot.log 2>&1 &
    while kill -0 $! 2>/dev/null; do
        if [ "$seconds" = 0 ]; then
            return
        fi
        sleep 1
        seconds=$((seconds - 1))
    done
    wait $! || echo "fvm: $1 failed with exit status $?" >>/var/log/fvm-boot.log
}

become_agent() {
    : >/var/log/fvm-boot.log
    # Each CPU keeps freed memory to itself, to have it at hand. Without a limit, this can be an
    # eighth of all memory in total, which the host would not get back.
    echo 256 >/proc/sys/vm/percpu_pagelist_high_fraction
    start_services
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
