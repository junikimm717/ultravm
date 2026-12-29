#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Runs before the snapshot is taken. What it uses is in memory when a VM starts from the snapshot,
# and does not have to be read from the disk again.
set -eu

# This lasts, because the snapshot includes it.
hostname playground
echo "127.0.0.1 localhost playground" >/etc/hosts

bash -lc true
python3 -c 'import json, random, math'
node -e 1
git --version
vim --version
