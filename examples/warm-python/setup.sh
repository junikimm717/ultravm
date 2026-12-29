#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Install what app.py needs. Runs once, as root, in a VM with internet access.
set -eu

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends python3 python3-numpy >/dev/null
apt-get clean
