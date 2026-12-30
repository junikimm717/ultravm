# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm limits": how many VMs may run at once, and that the others wait."""

import contextlib
import os
import signal
import subprocess
import time

from harness import IMAGE, CheckFailed, check, expect, succeeded

NO_PLACE = 123
IMAGE_MIB = 512  # memory of the test image


@contextlib.contextmanager
def limited(test, *limits):
    succeeded(test.fvm("limits", *limits))
    try:
        yield
        # A VM keeps its place until its memory is free, a moment longer than its fvm runs.
        deadline = time.monotonic() + 5
        while taken(test)[0] and time.monotonic() < deadline:
            time.sleep(0.01)
        expect(taken(test), [0, 0], "places taken when all VMs have ended")
    finally:
        succeeded(test.fvm("limits", "vms=none", "memory=none"))


def start_run(test, script, *options):
    """Start "fvm run" without waiting for it."""
    return subprocess.Popen(
        [test.fvm_path, "run", *options, IMAGE, "--", "sh", "-c", script],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


def finish(client, seconds=20):
    """Wait for it, and return its output."""
    try:
        output, errors = client.communicate(timeout=seconds)
    except subprocess.TimeoutExpired:
        client.kill()
        raise CheckFailed(f"a VM still waits or runs after {seconds} s") from None
    if client.returncode:
        raise CheckFailed(f"exit status {client.returncode}: {errors}")
    return output


def taken(test):
    """What "fvm limits" shows, as [VMs, MiB]."""
    lines = succeeded(test.fvm("limits")).stdout.splitlines()
    return [int(line.replace(",", " ").split()[1].removesuffix("MiB")) for line in lines]


def tells_status(test, *options):
    """Exit status of a VM that waits only a moment."""
    return test.run("true", options=["-W", 0.3, *options]).returncode


def pid_of(test, name):
    return int((test.scratch / "fvm" / f"{name}.pid").read_text())


@check("no more VMs run at once than the limit allows")
def check_no_more_vms_run_at_once_than_the_limit(test):
    def seconds_for_six():
        start = time.monotonic()
        for client in [start_run(test, "sleep 0.5") for _ in range(6)]:
            finish(client)
        return time.monotonic() - start

    without = seconds_for_six()
    with limited(test, "vms=2"):
        limited_to_two = seconds_for_six()
    if without > 1.4 or not 1.5 <= limited_to_two < 2.5:
        raise CheckFailed(f"6 VMs of 0.5 s: {without:.1f} s, two at a time {limited_to_two:.1f} s")


@check("a VM that stays keeps its place until it ends, however it ends")
def check_a_vm_that_stays_keeps_its_place(test):
    with limited(test, "vms=1"):
        with test.started("stays"):
            expect(tells_status(test), NO_PLACE)
        expect(tells_status(test, "-W", 5), 0, "status after fvm stop")
        with test.started("dies"):
            os.kill(pid_of(test, "dies"), signal.SIGKILL)
            expect(tells_status(test, "-W", 5), 0, "status after kill -9")


@check("the memory that VMs may use is limited")
def check_the_memory_that_vms_may_use_is_limited(test):
    with limited(test, f"memory={2 * IMAGE_MIB + 300}"), test.started("big", ["-q", 200]):
        expect(taken(test), [1, IMAGE_MIB + 200])
        expect(tells_status(test, "-q", 100), 0)
        expect(tells_status(test, "-q", 101), NO_PLACE)
        never_fits = test.run("true", options=["-q", 5000])
        expect(never_fits.returncode, 125, "status of a VM that is bigger than the limit")


@check("VMs that wait start in the order in which they came")
def check_vms_that_wait_start_in_the_order(test):
    order = test.scratch / "order"
    with limited(test, "vms=1"), open(order, "w+") as file:
        with test.started("first"):
            clients = []
            for number in range(8):
                command = [test.fvm_path, "run", IMAGE, "--", "echo", str(number)]
                clients.append(subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=file))
                time.sleep(0.05)
            clients[2].kill()  # must not hold up those behind it
        for client in clients:
            client.wait(timeout=20)
        file.seek(0)
        expect(file.read().split(), list("0134567"))


@check("changed limits also count for VMs that already wait")
def check_changed_limits_also_count_for_vms_that_wait(test):
    with limited(test, "vms=1"), test.started("busy"):
        client = start_run(test, "echo started")
        time.sleep(1.3)
        expect(client.poll(), None, "status while it has to wait")
        succeeded(test.fvm("limits", "vms=2"))
        output, errors = client.communicate(timeout=10)
        expect(output, "started\n")
        expect("waiting for other VMs" in errors, True, "whether it said that it waits")


@check("waiting does not count for the time limit")
def check_waiting_does_not_count_for_the_time_limit(test):
    with limited(test, "vms=1"):
        first = start_run(test, "sleep 1.5")
        time.sleep(0.3)
        expect(finish(start_run(test, "sleep 0.5; echo done", "-t", "1")), "done\n")
        finish(first)


# Writes to 300 MB, and looks whether it all arrives and nothing old is in there
USE_MEMORY = """
memory = bytearray(300 << 20)
pages = range(0, len(memory), 4096)
assert not any(memory[page] for page in pages)
for page in pages:
    memory[page] = page // 4096 % 251 + 1
assert all(memory[page] == page // 4096 % 251 + 1 for page in pages)
"""


@check("a VM gives memory back that it does not use any more")
def check_a_vm_gives_memory_back(test):
    def megabytes(key):
        lines = (line.split() for line in open(f"/proc/{vm}/status"))
        return next(int(line[1]) >> 10 for line in lines if line[0] == key)

    with test.started("gives-back") as execute:
        vm = pid_of(test, "gives-back")
        before = megabytes("RssAnon:")
        for _ in range(2):  # the second time, it gets memory that it had given back
            succeeded(execute("python3", "-c", USE_MEMORY))
            deadline = time.monotonic() + 10
            while megabytes("RssAnon:") > before + 60 and time.monotonic() < deadline:
                time.sleep(0.05)
            left = megabytes("RssAnon:") - before
            expect(left <= 60, True, f"whether little is left of 300 MB: {left}")
        expect(megabytes("VmHWM:") > before + 250, True, "whether it had used them")


@check("limits that make no sense are refused")
def check_limits_that_make_no_sense_are_refused(test):
    for wrong in ("vms=0", "vms=-1", "vms=2x", "memory=4G", "cpus=3", "vms"):
        expect(test.fvm("limits", wrong).returncode, 125, f"status for {wrong}")
    with limited(test, "vms=7", "memory=9000"):
        succeeded(test.fvm("limits", "vms=none"))
        expect(taken(test), [0, 0])
        expect(succeeded(test.fvm("limits")).stdout.count("no limit"), 1)
