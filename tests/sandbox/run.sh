#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Checks that a guest which has taken over the process of fastvm cannot do anything harmful with it.
#
# usage: run.sh
#   KERNEL=FILE    guest kernel (default: build/vmlinux)
#   SNAPSHOT=FILE  attack from inside a clone of this snapshot, not from a VM that boots. It must
#                  have been taken with build/tests/fastvm-attack, by a guest that prints "@" when
#                  it continues
#
# Uses a build of fastvm that contains attack.c, and makes it first if it is missing or outdated.
set -euo pipefail
cd "$(dirname "$0")/../.."

KERNEL=${KERNEL:-build/vmlinux}
SNAPSHOT=${SNAPSHOT:-}
FASTVM=build/tests/fastvm-attack
HOST_SERVER_PORT=18999 # as in attack.c
ESCAPE_FILE=/tmp/fastvm-escape

# exit statuses
KILLED_BY_FILTER=159 # 128 + SIGSYS
REFUSED=40
SUCCEEDED=41

# the numbers in attack.c
NAMES=(none open-file create-file connect-to-host execute-program create-process
    map-executable-memory make-memory-executable type-into-terminal other-kvm-ioctl signal-parent
    trace-parent i386-syscall x32-syscall create-user-namespace io-uring count-open-fds)
HARMLESS=99

work=$(mktemp -d)
server=
failures=0

clean_up() {
    [ -z "$server" ] || kill "$server"
    rm -rf "$work" "$ESCAPE_FILE"
}
trap clean_up EXIT

build_initrd() {
    cp build/tests/init "$work/init"
    (cd "$work" && echo init | cpio -o -H newc --quiet >initrd.cpio)
}

start_host_server() {
    mkdir "$work/www"
    python3 -m http.server -d "$work/www" -b 127.0.0.1 "$HOST_SERVER_PORT" >/dev/null 2>&1 &
    server=$!
    for _ in {1..50}; do
        if (: <"/dev/tcp/127.0.0.1/$HOST_SERVER_PORT") 2>/dev/null; then
            return
        fi
        sleep 0.1
    done
    echo "cannot start a server on port $HOST_SERVER_PORT" >&2
    exit 1
}

# attack NUMBER SANDBOX_MODE [VARIABLE=VALUE...]: sets $status and $output
attack() {
    local number=$1 mode=$2
    shift 2
    local vm=(-n user -d "$work/initrd.cpio,ro" -k "$KERNEL" -i "$work/initrd.cpio"
        -a "console=ttyS0 quiet reboot=t")
    [ -z "$SNAPSHOT" ] || vm=(-r "$SNAPSHOT")
    status=0
    { # the outer redirection hides bash's own message about processes that were killed
        env "$@" ATTACK="$number" timeout 10 "$FASTVM" -S "$mode" "${vm[@]}" \
            </dev/null >"$work/output" 2>&1 || status=$?
    } 2>/dev/null
    output=$(grep -aE "ATTACK|ESCAPED" "$work/output" || true)
}

# expect STATUS NUMBER SANDBOX_MODE [VARIABLE=VALUE...]
expect() {
    local expected=$1 number=$2 result=ok
    shift
    attack "$@"
    if [ "$status" != "$expected" ]; then
        result="FAIL (exit status $status, expected $expected)"
        failures=$((failures + 1))
    fi
    printf '  %-24s %s  %s\n' "${NAMES[$number]:-harmless}" "$result" "$output"
}

make -s "$FASTVM" build/tests/init build/tests/start_order
build_initrd
start_host_server

echo "Threads wait until they are released, which fastvm does once the sandbox is complete:"
if ! build/tests/start_order; then
    failures=$((failures + 1))
fi

echo "Without the sandbox, attacks succeed (so the tests below mean something):"
for number in 1 3 5 6 10; do
    expect "$SUCCEEDED" "$number" off
done

echo "With the sandbox, something harmless is still possible:"
expect "$SUCCEEDED" "$HARMLESS" on

for origin in vCPU helper; do
    echo "With the sandbox, attacks from a $origin thread get the process killed:"
    variables=()
    [ "$origin" = vCPU ] || variables=(ATTACK_THREAD=1)
    for number in {1..16}; do
        expect "$KILLED_BY_FILTER" "$number" on "${variables[@]}"
    done
done

for mode in on no-userns; do
    echo "Without the system call filter, the layers below refuse attacks (-S $mode):"
    for number in 1 2 3 4 10 11; do
        expect "$REFUSED" "$number" "$mode" ATTACK_NOFILTER=1
    done
    attack 16 "$mode" ATTACK_NOFILTER=1
    echo "  for information, open file descriptors: $output"
done

echo "$failures failures"
[ "$failures" = 0 ]
