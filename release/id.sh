#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Print what identifies this build: VERSION, and a hash of all code that snapshots depend on.
# A snapshot only works with the VMM, kernel and agent that made it, and contains what the start
# script of images has done. So fvm makes a new one when any of these changes.
set -euo pipefail

# The order of the files must not depend on the user's language.
export LC_ALL=C

cd "$(dirname "$0")/.."
hash=$(cat src/vmm/*.[ch] src/agent/*.[ch] src/cli/image_init.sh kernel/config \
    kernel/patches/*.patch | sha256sum)
echo "$(cat VERSION)-${hash:0:12}"
