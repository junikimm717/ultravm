#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# The first process in the VM. Runs setup.sh if the kernel command line says so, or else app.py.
set -eu

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root

power_off() {
    sync
    mount -o remount,ro /
    echo b >/proc/sysrq-trigger
    sleep 9
}

mount -t proc proc /proc
mount -t sysfs sys /sys
mkdir -p /dev/pts /dev/shm
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t tmpfs tmpfs /run

if grep -q example.setup /proc/cmdline; then
    # The kernel got an address by DHCP, and with it the name server.
    grep ^nameserver /proc/net/pnp >/etc/resolv.conf
    /example/setup.sh && echo "setup finished"
else
    /example/app.py || echo "app.py failed"
fi
power_off
