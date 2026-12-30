#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Tries Linux features that programs rely on. Prints one line for each that is missing, then how
# many it tried. Needs the program built from ia32.c in the current directory.
set -euo pipefail

tried=0
work=$(mktemp -d)

check() {
    local name=$1 output
    shift
    tried=$((tried + 1))
    output=$("$@" 2>&1) || echo "missing $name: ${output:0:120}"
}

# Calls with nonsense arguments may fail, but not because the kernel does not know them.
system_call() {
    local name=$1
    shift
    # shellcheck disable=SC2016 # the variables are Perl's
    check "$name" perl -e 'syscall($ARGV[0] + 0, map { $_ + 0 } @ARGV[1 .. $#ARGV]) >= 0
        or !$!{ENOSYS} or die "no such system call\n"' -- "$@"
}

filesystem() {
    check "file system $1" grep -qw "$1" /proc/filesystems
}

cgroup2() {
    mkdir "$work/cgroup" &&
        mount -t cgroup2 cgroup "$work/cgroup" &&
        mkdir "$work/cgroup/child" &&
        grep -q memory "$work/cgroup/cgroup.controllers" &&
        grep -q cpu "$work/cgroup/cgroup.controllers"
}

overlayfs() {
    cd "$work" && mkdir lower upper overlay_work merged && echo old >lower/file &&
        mount -t overlay overlay -o lowerdir=lower,upperdir=upper,workdir=overlay_work merged &&
        echo new >merged/file && grep -q new upper/file && grep -q old lower/file
}

loop_device() {
    truncate -s 32M "$work/disk" && mkfs.ext4 -q "$work/disk" && mkdir "$work/mounted" &&
        mount -o loop "$work/disk" "$work/mounted" && echo text >"$work/mounted/file"
}

pipes() {
    [ "$(head -c 50M /dev/zero | wc -c)" = 52428800 ]
}

listen_on_tcp() {
    perl -MSocket -e 'socket(S, PF_INET, SOCK_STREAM, 0) && bind(S, sockaddr_in(0, INADDR_ANY))
        && listen(S, 1) or die "$!\n"'
}

check "32-bit programs" ./ia32
check "namespaces" unshare -Urnmpf --mount-proc true
check "cgroup2" cgroup2
check "overlayfs" overlayfs
check "loop devices" loop_device
check "terminals" script -qc true /dev/null
check "pipes" pipes
check "processes" perl -e 'for (1 .. 200) { fork // die or exit } 1 while wait > 0'
check "TCP" listen_on_tcp
clock=/sys/devices/system/clocksource/clocksource0/current_clocksource
check "clock source tsc" grep -q tsc "$clock"

# Numbers from arch/x86/entry/syscalls/syscall_64.tbl in the Linux source
system_call quotactl 179 0 0 0 0
system_call io_setup 206 0 0
system_call keyctl 250 0 -3 0
system_call inotify_init1 294 0
system_call perf_event_open 298 0 0 -1 -1 0
system_call fanotify_init 300 0 0
system_call bpf 321 0 0 0
system_call userfaultfd 323 0
system_call rseq 334 0 0 0 0
system_call io_uring_setup 425 0 0
system_call pidfd_open 434 1 0
system_call clone3 435 0 0
system_call openat2 437 -100 0 0 0
system_call landlock_create_ruleset 444 0 0 1
system_call memfd_secret 447 0
system_call futex_waitv 449 0 0 0 0
system_call mseal 462 0 0 0

for name in ext4 overlay tmpfs fuse squashfs erofs proc cgroup2 bpf tracefs hugetlbfs vfat \
    iso9660 autofs; do
    filesystem "$name"
done

# The first is about the processor of the host, and no problem of ours
dmesg | grep -v 'Speculative Return Stack Overflow' | grep -E 'WARNING|BUG|Oops|Call Trace|warp' |
    sed 's/^/missing silence in the kernel log: /' || true
echo "tried $tried"
