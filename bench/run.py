#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Measures how long VMs take to start, from just before the program is run until the guest reports.

The program that measures and the VM must not share a CPU: whichever of them waits for the other can
then lose up to 4 ms, until the next tick of the scheduler. So with --cpus the VMs get these CPUs,
and this program stays on the others. Numbers from a busy machine mean little.
"""

import argparse
import contextlib
import os
import pathlib
import platform
import select
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
GUESTS = ROOT / "tests/guests"
IMAGE = "test"
MARK = b"@UP@"
WARM_UP_RUNS = 2
CONSOLE = "console=ttyS0 quiet reboot=t panic=-1"
QEMU = "qemu-system-x86_64"


class Bench:
    """The fvm to measure, the CPUs to use, and files prepared for the VMs."""

    def __init__(self, fvm, cpus, scratch):
        self.fvm = str(pathlib.Path(fvm).resolve())
        self.programs = pathlib.Path(self.fvm).parent
        self.scratch = pathlib.Path(scratch)
        self.own_cpus = os.sched_getaffinity(0) - cpus if cpus else os.sched_getaffinity(0)
        self.vm_cpus = cpus or self.own_cpus
        home = os.environ.setdefault("FVM_HOME", str(ROOT / "build/test-home"))
        self.home = pathlib.Path(home).resolve()
        os.environ["XDG_RUNTIME_DIR"] = str(self.scratch)  # keeps our VMs apart from the user's

    def prepare(self):
        name = self.home / "names" / IMAGE
        if not name.exists():
            subprocess.run([self.fvm, "image", "build", IMAGE, ROOT / "images" / IMAGE], check=True)
        self.image = self.home / f"images/{name.read_text().split()[0]}.ext4"
        subprocess.run([self.fvm, "run", IMAGE, "--", "true"], check=True)
        self.make_initrd()
        self.make_snapshot()

    def make_initrd(self):
        """A root file system that only has tests/guests/init.c."""
        subprocess.run(["make", "-s", "-C", ROOT, "build/tests/init"], check=True)
        with open(self.scratch / "initrd", "wb") as initrd:
            pack = ["cpio", "-o", "-H", "newc", "--quiet"]
            subprocess.run(
                pack, input=b"init\n", stdout=initrd, cwd=ROOT / "build/tests", check=True
            )

    def make_snapshot(self):
        disk, script = self.scratch / "disk.ext4", self.scratch / "script"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", self.image, disk], check=True)
        disk.chmod(0o600)
        text = (GUESTS / "clone.sh").read_bytes()
        script.write_bytes(text + b"\n" * (-len(text) % 4096))
        root = f"{CONSOLE} root=/dev/vda rw init=/bin/bash /dev/vdb"
        command = self.fastvm("-s", self.scratch / "snapshot", "-d", disk, "-d", f"{script},ro")
        subprocess.run(
            [*command, "-m", "512", "-a", root],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
            timeout=30,
        )

    def fastvm(self, *options):
        """Command line that boots our kernel."""
        return [
            str(self.programs / "fastvm"),
            *("-k", str(self.programs / "vmlinux")),
            *map(str, options),
        ]

    def spawn(self, command, output):
        """Start a program on the CPUs for VMs. It inherits them from us."""
        # The VM may outlive the program, so it must not get our own output, which someone may
        # be reading until the last copy of it is closed.
        actions = [
            (os.POSIX_SPAWN_OPEN, 0, os.devnull, os.O_RDONLY, 0),
            (os.POSIX_SPAWN_OPEN, 1, os.devnull, os.O_WRONLY, 0)
            if output is None
            else (os.POSIX_SPAWN_DUP2, output, 1),
            (os.POSIX_SPAWN_OPEN, 2, os.devnull, os.O_WRONLY, 0),
        ]
        os.sched_setaffinity(0, self.vm_cpus)
        try:
            return os.posix_spawnp(command[0], command, os.environ, file_actions=actions)
        finally:
            os.sched_setaffinity(0, self.own_cpus)

    def until_mark(self, command, copies=1):
        """Start copies of a VM at once. Returns the ms until all have written MARK."""
        pipes = [os.pipe() for _ in range(copies)]
        poller = select.poll()
        texts = {}
        start = time.perf_counter()
        processes = [self.spawn(command, write_end) for _, write_end in pipes]
        for read_end, write_end in pipes:
            os.close(write_end)
            poller.register(read_end, select.POLLIN)
            texts[read_end] = b""
        try:
            wait_for_marks(poller, texts, command)
            return (time.perf_counter() - start) * 1000
        finally:
            for process in processes:
                with contextlib.suppress(ProcessLookupError):
                    os.kill(process, 9)
                os.waitpid(process, 0)
            for read_end, _ in pipes:
                os.close(read_end)

    def until_exit(self, command):
        """Returns the ms until the program ends, which it must do with status 0."""
        start = time.perf_counter()
        _, status = os.waitpid(self.spawn(command, None), 0)
        elapsed = (time.perf_counter() - start) * 1000
        if status:
            sys.exit(f"failed with status {os.waitstatus_to_exitcode(status)}: {command}")
        return elapsed


def wait_for_marks(poller, texts, command):
    waiting = set(texts)
    while waiting:
        ready = poller.poll(20000)
        if not ready:
            sys.exit(f"no answer from the VM in 20 s: {command}")
        for read_end, _ in ready:
            data = os.read(read_end, 65536)
            texts[read_end] += data
            if MARK in texts[read_end]:
                waiting.discard(read_end)
                poller.unregister(read_end)
            elif not data:
                sys.exit(f"the VM ended early: {command}\n{texts[read_end][-2000:].decode()}")


def qemu_microvm(bench):
    """QEMU with its smallest machine type, and as few devices as our own VMs have."""
    machine = "microvm,acpi=off,pit=on,pic=on,rtc=on,isa-serial=on,x-option-roms=off"
    return [
        *(QEMU, "-M", machine, "-bios", "qboot.rom", "-enable-kvm", "-cpu", "host"),
        *("-m", "512", "-smp", "1", "-nodefaults", "-no-user-config", "-no-reboot"),
        *("-display", "none", "-serial", "stdio"),
        *("-kernel", str(bench.programs / "vmlinux"), "-initrd", str(bench.scratch / "initrd")),
        *("-append", CONSOLE),
    ]


def measurements(bench):
    """What to measure: name, and a function that does it once and returns ms."""
    boot = bench.fastvm("-m", 512, "-i", bench.scratch / "initrd", "-a", CONSOLE)
    clone = [str(bench.programs / "fastvm"), "-r", str(bench.scratch / "snapshot")]
    run = [bench.fvm, "run", IMAGE, "--", "true"]
    execute = [bench.fvm, "exec", "bench", "--", "true"]
    yield "boot, 1 CPU", lambda: bench.until_mark(boot)
    yield "boot, 4 CPUs", lambda: bench.until_mark([*boot, "-p", "4"])
    if shutil.which(QEMU):
        yield "boot in QEMU microvm, 1 CPU", lambda: bench.until_mark(qemu_microvm(bench))
    yield "clone of a snapshot", lambda: bench.until_mark(clone)
    yield "100 clones at once, all ready", lambda: bench.until_mark(clone, copies=100)
    yield "fvm run", lambda: bench.until_exit(run)
    yield "fvm exec in a running VM", lambda: bench.until_exit(execute)


def measure(name, once, runs):
    times = []
    for number in range(WARM_UP_RUNS + runs):
        elapsed = once()
        if number >= WARM_UP_RUNS:
            times.append(elapsed)
        time.sleep(0.02)  # the kernel still takes the previous VM apart
    p90 = statistics.quantiles(times, n=10, method="inclusive")[8]
    row = f"{min(times):8.2f} {statistics.median(times):8.2f} {p90:8.2f} {runs:6}"
    print(f"{name:32} {row}", flush=True)


def parse_cpus(text):
    """Turn a list like 2,4-6 into a set of numbers."""
    cpus = set()
    for part in text.split(","):
        first, _, last = part.partition("-")
        cpus.update(range(int(first), int(last or first) + 1))
    return cpus


def parse_arguments():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("fvm", nargs="?", default=ROOT / "build/fvm", help="default: build/fvm")
    parser.add_argument("--runs", type=int, default=40, help="of each measurement (default: 40)")
    parser.add_argument("--cpus", type=parse_cpus, default=set(), help="for the VMs, like 2,4-6")
    parser.add_argument("--only", default="", metavar="TEXT", help="rows with TEXT in the name")
    options = parser.parse_args()
    if options.runs < 2:
        parser.error("--runs must be at least 2")
    allowed = os.sched_getaffinity(0)
    if not options.cpus <= allowed or options.cpus == allowed:
        parser.error(f"--cpus must leave some for this program, out of {sorted(allowed)}")
    return options


def main():
    options = parse_arguments()
    if not os.access(options.fvm, os.X_OK):
        sys.exit(f"there is no program {options.fvm}: run make first, or name another fvm")
    if not os.access("/dev/kvm", os.R_OK | os.W_OK):
        sys.exit("no access to /dev/kvm: turn on virtualization, or join the group that owns it")
    with tempfile.TemporaryDirectory(prefix="fvm-bench-") as scratch:
        bench = Bench(options.fvm, options.cpus, scratch)
        bench.prepare()
        subprocess.run([bench.fvm, "start", IMAGE, "bench"], check=True)
        try:
            version = subprocess.check_output([bench.fvm, "version"], text=True).strip()
            print(f"fvm {version}, Linux {platform.release()}, times in ms")
            print(f"{'':32} {'min':>8} {'median':>8} {'p90':>8} {'runs':>6}")
            for name, once in measurements(bench):
                if options.only in name:
                    measure(name, once, options.runs)
        finally:
            subprocess.run([bench.fvm, "stop", "bench"], check=True)


if __name__ == "__main__":
    main()
