#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare a GitHub runner for running VMs. Changes system settings, so do not run it elsewhere.
set -euo pipefail

if [ ! -e /dev/kvm ]; then
    echo "::error::This runner has no /dev/kvm. Use one with nested virtualization," \
        "or a self-hosted runner."
    exit 1
fi
sudo apt-get update -qq
sudo apt-get install -y -qq passt zstd e2fsprogs cpio socat

# After the packages, because installing them can set the permissions again. The rule is for the
# case that this happens once more.
echo 'KERNEL=="kvm", MODE="0666"' | sudo tee /etc/udev/rules.d/99-kvm.rules >/dev/null
sudo udevadm control --reload-rules
sudo chmod 666 /dev/kvm

# Ubuntu forbids unprivileged user namespaces by default, but the sandbox needs them.
restriction=kernel.apparmor_restrict_unprivileged_userns
if [ -e "/proc/sys/${restriction//.//}" ]; then
    sudo sysctl -q "$restriction=0"
fi

if ! grep -q -- --dns-host <<<"$(passt --help 2>&1)"; then
    echo "::error::The passt of this runner is too old. Use a newer Ubuntu."
    exit 1
fi

grep -m1 'model name' /proc/cpuinfo
