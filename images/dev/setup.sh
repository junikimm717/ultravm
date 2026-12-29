#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Install the packages of the dev image. Runs once, as root, in a VM with internet access.
set -eu

# The state of the Debian package archive to install from. Change it to get newer packages.
archive_date=20261215T000000Z

rm -f /etc/apt/sources.list.d/*
# The signatures of an old archive have expired by definition, hence check-valid-until=no.
printf 'deb [check-valid-until=no] http://snapshot.debian.org/archive/%s\n' \
    "debian/$archive_date bookworm main" \
    "debian-security/$archive_date bookworm-security main" >/etc/apt/sources.list

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    build-essential ca-certificates cmake curl git iproute2 nodejs npm procps \
    python3 python3-pip python3-venv >/dev/null

# Smaller images are quicker to copy and export.
apt-get clean
rm -rf /var/lib/apt/lists/*
