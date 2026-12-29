#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Boots a VM that takes a snapshot of itself. Each clone then says "@UP@" and ends.
set -euo pipefail
/usr/bin/mount -t sysfs sys /sys
echo 1 >/sys/kernel/fastvm/snapshot
echo "@UP@"
/usr/bin/stty -F /dev/console sane # waits for the console
/usr/bin/mount -t proc proc /proc
echo b >/proc/sysrq-trigger
/usr/bin/sleep 5
