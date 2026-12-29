# SPDX-License-Identifier: GPL-2.0-only
"""Checks that the disk of a kept VM grows when it is needed, and gives space back."""

import os
import subprocess

from harness import ROOT, CheckFailed, check, expect, succeeded
from keep import kept, switch_off, vm_files

MIB = 1 << 20
IMAGE_MIB = 1024  # size of the test image's disk
# Several ordinary users write at once, while root reserves space for a big file
WRITE_AT_ONCE = """
mkdir -m 777 /data
for i in 1 2 3 4; do
    setpriv --reuid 1234 --clear-groups sh -c "yes $i | head -c 400M > /data/$i" &
done
fallocate -l 1500M /data/reserved || echo failed
wait
for i in 1 2 3 4; do yes $i | head -c 400M | cmp - /data/$i || echo damaged; done
"""


def disk_of(test, name):
    return next(path for path in vm_files(test, name) if path.suffix == ".ext4").stat()


@check("a kept disk grows for several users at once, and shrinks after deleting")
def check_growth(test):
    with kept(test) as (name, execute):
        before = disk_of(test, name)
        done = succeeded(execute("sh", "-c", WRITE_AT_ONCE, timeout=60))
        expect(done.stdout + done.stderr, "", "complaints")
        full = disk_of(test, name)
        if full.st_size <= before.st_size:
            raise CheckFailed(f"the disk still has {full.st_size} bytes")
        # There is more to have than what the file system has now, and programs can see that
        free = int(succeeded(execute("sh", "-c", "df -m --output=avail / | tail -1")).stdout)
        if free <= full.st_size / MIB:
            raise CheckFailed(f"only {free} MiB seem to be free")
        succeeded(execute("sh", "-c", "rm -r /data"))
        succeeded(test.fvm("stop", name))
        kept_mib = (full.st_blocks - disk_of(test, name).st_blocks) * 512 / MIB
        if kept_mib < 1000:
            raise CheckFailed(f"stopping gave back only {kept_mib:.0f} MiB of 1600")


@check("a kept disk grows if there are too many files")
def check_growth_for_files(test):
    # 1 GiB has room for 65536 files. Links and big directories would not count
    script = "import os\nfor i in range(70000): os.close(os.open(f'/root/{i}', os.O_CREAT))"
    with kept(test) as (_, execute):
        succeeded(execute("python3", "-c", script))
        expect(execute("sh", "-c", "ls /root | wc -l").stdout, "70000")


@check("-q limits how much a kept disk grows, and a sudden end does not harm it")
def check_growth_limit(test):
    limit = IMAGE_MIB + 500
    fill = "cat /dev/zero > /root/big; stat -c %s /root/big; echo x > /root/x; cat /root/x"
    with kept(test, options=["-q", limit]) as (name, execute):
        filled = execute("sh", "-c", fill)
        expect("No space left" in filled.stderr, True, f"explanation in {filled.stderr!r}")
        expect(disk_of(test, name).st_size, limit * MIB, "size of the disk")
        switch_off(test, name)
        succeeded(test.fvm("start", "-q", limit, name))
        succeeded(execute("sh", "-c", "rm /root/big; echo x > /root/x; sync"))
        expect(disk_of(test, name).st_size, limit * MIB, "size of the disk later")


@check("a kept disk leaves some space on this computer")
def check_growth_on_a_full_computer(test):
    """In a small file system in memory, which an ordinary user can only have in a namespace."""
    size_mib = 3000
    inside = subprocess.run(
        ["unshare", "-rm", ROOT / "tests/small-home.sh", test.programs, str(size_mib)],
        env={**os.environ, "IMAGE_DISK": str(test.disk), "SMALL_HOME": str(test.scratch / "small")},
        capture_output=True,
        text=True,
        timeout=60,
    )
    said = succeeded(inside).stdout.split()
    expect(said[0], "full", "what the VM said")
    free = int(said[1])
    # A tenth is never used. What the guest had already been promised is.
    if not 150 < free < 1000:
        raise CheckFailed(f"{free} MiB of {size_mib} were left")
