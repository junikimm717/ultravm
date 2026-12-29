#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The part of release/build.sh that runs in the container, without network access.
# Reads the repository from /src and the Linux archive from /dl, works in /work, writes to /out.
set -euo pipefail

umask 022
SOURCE_DATE_EPOCH=$(date -d "$(cat /src/release/date) UTC" +%s)
export SOURCE_DATE_EPOCH LC_ALL=C TZ=UTC

# These end up in /proc/version.
export KBUILD_BUILD_TIMESTAMP="@$SOURCE_DATE_EPOCH" KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_USER=fvm KBUILD_BUILD_HOST=release

name=fvm-$(cat /src/VERSION)-x86_64

make -C /src --no-print-directory BUILD=/work/build DOWNLOADS=/dl STATIC=1 all web swarm
/src/release/assemble.sh /work/build "/work/$name"

cd /work
tar --sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner --format=gnu \
    -cf - "$name" | zstd -q -19 -T1 -o "/out/$name.tar.zst"
cd /out
sha256sum "$name.tar.zst" >"$name.tar.zst.sha256"
