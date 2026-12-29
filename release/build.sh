#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the release in a container, into dist/. The result depends only on the source code.
#
#   release/build.sh          build once
#   release/build.sh check    build twice from nothing, and fail if the results differ
#
# ENGINE selects the container program (default: podman, or else docker).
set -euo pipefail

cd "$(dirname "$0")/.."
engine=${ENGINE:-$(command -v podman || command -v docker || true)}
if [ -z "$engine" ]; then
    echo "release/build.sh: needs podman or docker" >&2
    exit 1
fi

# build_into DIRECTORY
build_into() {
    local user=()
    # Rootless podman maps root in the container to the current user. Docker does not.
    if [[ $engine == *docker ]]; then
        user=(--user "$(id -u):$(id -g)")
    fi
    rm -rf "$1" build/release-work
    mkdir -p "$1" build/release-work
    "$engine" run --rm --network none --security-opt label=disable "${user[@]}" \
        -v "$PWD:/src:ro" -v "$PWD/build/dl:/dl:ro" \
        -v "$PWD/build/release-work:/work" -v "$PWD/$1:/out" \
        fvm-toolchain /src/release/build-in-container.sh
    rm -rf build/release-work
}

# The build itself has no network access, so everything has to be there before.
mkdir -p build
scripts/build-kernel.sh download build
"$engine" build -q -t fvm-toolchain -f release/Containerfile release >/dev/null

build_into build/release-1
if [ "${1:-}" = check ]; then
    build_into build/release-2
    if ! cmp build/release-1/*.zst build/release-2/*.zst; then
        echo "not reproducible: compare build/release-1 and build/release-2" >&2
        exit 1
    fi
    echo "reproducible: both builds are identical"
    rm -r build/release-2
fi

rm -rf dist
mv build/release-1 dist
cat dist/*.sha256
