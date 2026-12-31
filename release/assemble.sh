#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Put together the directory that users unpack and install: this repository, plus lib/ with the
# finished programs, install.sh and checksums. So all links and paths in the documentation work.
#
#   release/assemble.sh BUILD DESTINATION
set -euo pipefail

build=$(realpath "$1")
destination=$(realpath -m "$2")
cd "$(dirname "$0")/.."

rm -rf "$destination"
mkdir -p "$destination/lib"

for program in fastvm fvm fvm-agent; do
    strip -o "$destination/lib/$program" "$build/$program"
done
cp "$build/vmlinux" "$build/fvm-image" "$build"/image_* "$destination/lib/"
for program in fvm-web ultravm; do # not there if Go is not
    if [ -e "$build/$program" ]; then
        cp "$build/$program" "$destination/lib/"
    fi
done
cp "$build/id" "$destination/lib/VERSION"
cp -R src/completion "$destination/lib/"
cp release/install.sh "$destination/"

# The GPL requires the complete source. The unmodified Linux archive is not included, but
# release/sources.sha256 names it. The check keeps private files from slipping in.
# lib/, install.sh and SHA256SUMS are there already if we are building from a release.
python3 scripts/check-layout.py --places-only
sed 's,/$,,' .gitignore |
    tar --exclude=.git --exclude-from=- --exclude=./lib --exclude=./install.sh \
        --exclude=./SHA256SUMS -cf - . |
    tar -xf - -C "$destination"

chmod -R u=rwX,go=rX "$destination"
cd "$destination"
find . -type f -print0 | sort -z | xargs -0 sha256sum >"$build/SHA256SUMS"
mv "$build/SHA256SUMS" .
