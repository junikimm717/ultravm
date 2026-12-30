#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Boots a VM that takes a snapshot of itself. Each clone then starts a few programs, and ends after
# 0.4 seconds.
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

mount -t proc proc /proc
mount -t sysfs sys /sys
echo 1 >/sys/kernel/fastvm/snapshot
ls -lR /etc >/dev/null
sleep 0.4
echo b >/proc/sysrq-trigger
sleep 5
