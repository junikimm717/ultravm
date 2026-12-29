#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Runs the end-to-end tests: tests/run.sh [FVM] [--only TEXT]
set -euo pipefail
exec python3 "$(dirname "$0")/run.py" "$@"
