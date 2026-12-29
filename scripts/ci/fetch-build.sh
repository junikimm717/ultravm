#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Download the output of a run of the Build workflow and install it into ./build/ci.
#
#   fetch-build.sh [RUN_ID]    default: the latest successful run on this branch
set -euo pipefail

run=${1:-}
if [ -z "$run" ]; then
    run=$(gh run list --workflow build.yml --branch "$GITHUB_REF_NAME" --status success --limit 1 \
        --json databaseId --jq '.[0].databaseId // empty')
fi
if [ -z "$run" ]; then
    echo "::error::There is no successful run of the Build workflow on $GITHUB_REF_NAME." \
        "Run it first, or give its run ID."
    exit 1
fi
echo "using build run $run" | tee -a "$GITHUB_STEP_SUMMARY"

gh run download "$run" --name fvm-release --dir dist
(cd dist && sha256sum -c ./*.sha256)
mkdir -p build/ci/unpacked
tar -C build/ci/unpacked --strip-components=1 -xf dist/fvm-*.tar.zst
PREFIX=$PWD/build/ci build/ci/unpacked/install.sh
build/ci/bin/fvm version | tee -a "$GITHUB_STEP_SUMMARY"
