#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Ends VMs at random moments while their disk grows, like a power failure in the VM would.

Afterwards the kernel of the VM has to mount the disk again, with every file that had been synced,
and a full check must find nothing wrong.
"""

import argparse
import concurrent.futures
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field

ROOT = pathlib.Path(__file__).resolve().parent.parent
FASTVM = ROOT / "build/fastvm"
KERNEL = ROOT / "build/vmlinux"
KERNEL_OPTIONS = "console=ttyS0 quiet reboot=t panic=-1 root=/dev/vda rw init=/bin/bash /dev/vdb"
DISK_LIMIT_MIB = 400_000  # Only reserved, never written to
ROUNDS_PER_DISK = 40  # numbers of files, before we start again with a small disk
WORKERS = 8
CHECK_TIME_LIMIT = 10

PREPARE = """
mount -t proc proc /proc
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p /root/d
cd /root/d
dmesg -n 1
"""
# Reserving space is quick and does not write it, so the disk has to grow all the time
GROW = """
i=$(ls | grep -c ok)
while :; do
    i=$((i + 1))
    fallocate -l 1900M big.$i || sleep 60
    echo $i > ok.$i
    sync
    echo synced $i
done
"""
CHECK = """
for file in ok.*; do
    [ ! -e "$file" ] || [ "$(cat "$file")" = "${file#ok.}" ] || echo "damaged: $file"
done
dmesg | grep -i 'ext4-fs error\\|mounting again'
echo written > /root/after || echo "damaged: cannot write"
echo found $(ls | grep -c ok)
cd /
sync
mount -o remount,ro /
sleep 0.05
echo b > /proc/sysrq-trigger
sleep 60
"""


@dataclass
class Result:
    ends: int = 0
    mounted_again: int = 0  # because the size changed in the journal: the difficult case
    problems: list = field(default_factory=list)


def boot(disk, script, time_limit):
    """Returns the complete lines on the console until the VM ends, or is killed."""
    command = [FASTVM, "-k", KERNEL, "-p", "2", "-g", str(DISK_LIMIT_MIB)]
    command += ["-d", disk, "-d", f"{script},ro", "-a", KERNEL_OPTIONS]
    try:
        output = subprocess.run(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=time_limit,
        ).stdout
    except subprocess.TimeoutExpired as error:
        output = error.stdout or b""
    return output.decode(errors="replace").split("\r\n")[:-1]


def last_number(lines, label):
    return max(
        [int(line.split()[1]) for line in lines if re.fullmatch(rf"{label} \d+", line)] or [-1]
    )


def find_problem(disk, lines, synced):
    found = last_number(lines, "found")
    if found < 0:
        return "it does not boot any more: " + " / ".join(lines[-8:])
    if found < synced:
        return f"{synced} files were synced, but only {found} are there"
    if complaints := [line for line in lines if "damaged" in line or "EXT4-fs error" in line]:
        return complaints[0]
    checked = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True)
    return f"e2fsck: {checked.stdout[-400:]}" if checked.returncode else None


def work(image, directory, seconds):
    result = Result()
    disk = directory / "disk.ext4"
    scripts = {"grow": PREPARE + GROW, "check": PREPARE + CHECK}
    for name, text in scripts.items():
        (directory / name).write_text(text.ljust(4096, "\n"))
    synced = ROUNDS_PER_DISK
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline and not result.problems:
        if synced >= ROUNDS_PER_DISK:
            subprocess.run(["cp", "--sparse=always", "--reflink=auto", image, disk], check=True)
            disk.chmod(0o600)
            synced = 0
        lines = boot(disk, directory / "grow", random.uniform(0.1, 0.5))
        synced = max(synced, last_number(lines, "synced"))
        lines = boot(disk, directory / "check", CHECK_TIME_LIMIT)
        result.ends += 1
        result.mounted_again += any("mounting again" in line for line in lines)
        if problem := find_problem(disk, lines, synced):
            result.problems.append(problem)
        synced = max(synced, last_number(lines, "found"))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=float, default=30)
    options = parser.parse_args()
    os.environ["PATH"] += ":/usr/sbin:/sbin"
    home = ROOT / "build/test-home"
    if not (home / "names/test").exists() or not shutil.which("e2fsck"):
        sys.exit("needs e2fsck, and the test image, which 'make test' builds")
    image = home / f"images/{(home / 'names/test').read_text().split()[0]}.ext4"
    with (
        tempfile.TemporaryDirectory(dir=ROOT / "build") as scratch,
        concurrent.futures.ThreadPoolExecutor(WORKERS) as pool,
    ):
        directories = [pathlib.Path(scratch) / str(number) for number in range(WORKERS)]
        for directory in directories:
            directory.mkdir()
        jobs = [pool.submit(work, image, path, options.seconds) for path in directories]
        results = [job.result() for job in jobs]
    problems = [problem for result in results for problem in result.problems]
    ends = sum(result.ends for result in results)
    difficult = sum(result.mounted_again for result in results)
    print(f"{ends} sudden ends, {difficult} right after growing, {len(problems)} damaged disks")
    for problem in problems:
        print(f"  {problem}")
    if not difficult:
        print("no VM ended right after growing, so this says little; use more --seconds")
    sys.exit(1 if problems or not difficult else 0)


if __name__ == "__main__":
    main()
