#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Boots a VM that writes something to memory, deletes it again, and then takes a snapshot of itself.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

mount -t sysfs sys /sys
mount -t proc proc /proc
mount -t tmpfs tmp /tmp
yes leftover | head -c 40M >/tmp/file || true
rm /tmp/file
echo 1 >/sys/kernel/fastvm/snapshot
echo b >/proc/sysrq-trigger
sleep 5
