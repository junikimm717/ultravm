#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Boots a busy VM that takes a snapshot of itself. Each clone then prints random numbers, its clock,
# and kernel warnings.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t tmpfs tmp /tmp

# The snapshot has to catch every CPU in the middle of using the random number generator.
cpus=$(nproc)
for ((i = 0; i < cpus; i++)); do
    while :; do head -c 100000 /dev/urandom | md5sum >"/tmp/busy$i"; done &
done
sleep 1.5
echo 1 >/sys/kernel/fastvm/snapshot

# From here on, everything runs once in every clone.
echo "random $(cat /proc/sys/kernel/random/uuid)"
echo "clock $(date +%s)"
readers=()
for ((i = 0; i < cpus; i++)); do
    head -c 12 /dev/urandom | od -An -tx1 | tr -d ' \n' >"/tmp/random$i" &
    readers+=($!)
done
wait "${readers[@]}"
for ((i = 0; i < cpus; i++)); do
    echo "random $(cat "/tmp/random$i")"
done
sleep 0.2
# Some processors announce how they treat split locks, or that the host lacks an update against one
# of their bugs (SRSO). Neither is a problem of ours.
dmesg | grep -vE 'split lock detection|Speculative Return Stack Overflow' |
    grep -iE 'warn|bug:|stalls|stalled|lockup|call trace|hung' |
    sed 's/^/problem /' || true
echo "finished clone"
stty -F /dev/console sane # waits until the console has printed everything, which a reset does not
echo b >/proc/sysrq-trigger
sleep 5
