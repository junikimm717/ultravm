#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Attacks the device code with generated input, in four ways at the same time.
#
# usage: run.sh [SECONDS]     (default 60)
#
# Interesting inputs are kept in build/ for the next time. If there is a problem, the input that
# causes it is in build/fuzz/KIND, and "build/tests/devices FILE" repeats it.
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD
duration=${1:-60}
logs=build/fuzz

make -s build/tests/devices build/tests/channel build/tests/vsock build/tests/snapshot

# Things that the generated input cannot find, because nothing crashes
build/tests/channel
build/tests/vsock

# fuzz KIND CORPUS PROCESSES [VARIABLE=VALUE]
fuzz() {
    local kind=$1 corpus=$root/build/$2 processes=$3
    shift 3
    mkdir -p "$logs/$kind" "$corpus"
    # The fuzzer reports problems with its exit status, but the logs say more
    (cd "$logs/$kind" && env "$@" nice timeout $((duration + 20)) "$root/build/tests/devices" \
        -max_total_time="$duration" -max_len=2048 -len_control=20 -timeout=10 \
        -jobs="$processes" -workers="$processes" "$corpus" >/dev/null 2>&1) || true
}

# count_in KIND PATTERN: in how many logs the pattern occurs
count_in() {
    grep -lE "$2" "$logs/$1"/fuzz-*.log | wc -l || true
}

rm -rf "$logs"
problem='SUMMARY|runtime error'
declare -A processes=([sequential]=6 [channel]=4 [direct]=6 [race]=4)
fuzz sequential corpus "${processes[sequential]}" &
fuzz channel corpus-channel "${processes[channel]}" CHANNEL=1 &
fuzz direct corpus-direct "${processes[direct]}" DIRECT=1 &
fuzz race corpus-race "${processes[race]}" RACE=1 &
result=0
# Damaged snapshots. Fewer processes, because each case starts another one
build/tests/snapshot "$duration" 2 | sed 's/^/snapshot: /' || result=1
wait

for kind in "${!processes[@]}"; do
    inputs=$(awk '/^Done [0-9]/ { sum += $2 } END { print sum + 0 }' "$logs/$kind"/fuzz-*.log)
    finished=$(count_in "$kind" '^Done')
    problems=$(count_in "$kind" "$problem")
    echo "$kind: $inputs inputs, $finished of ${processes[$kind]} processes finished," \
        "$problems found problems"
    # A process that did not get to the end is a failure, too
    if [ "$finished" != "${processes[$kind]}" ] || [ "$problems" != 0 ]; then
        result=1
    fi
done
grep -hE "$problem" "$logs"/*/fuzz-*.log | sort | uniq -c || true
exit $result
