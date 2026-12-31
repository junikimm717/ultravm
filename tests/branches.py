# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm fork" and "fvm checkpoint": VMs that go on from where a running one is."""

import os
import subprocess
import time

from harness import GUESTS, IMAGE, ROOT, CheckFailed, check, expect, guest_program, succeeded
from terminal import User

MAX_LAYERS = 64  # in src/vmm/snapshot_start.h
ROUNDS = [1024, 16384, 9, 509, 1024]  # of the tasks in tests/guests/rewrite_and_check.c
SERVER = """
import socket
memory = "from the original"
server = socket.create_server(("127.0.0.1", 8000))
while True: server.accept()[0].sendall(memory.encode())
"""
ASK = "import socket; print(socket.create_connection(('127.0.0.1', 8000)).recv(99).decode())"
CONNECT = "import socket; socket.create_connection(('1.1.1.1', 443), 1)"
IS_LISTENING = "until grep -q :1F40 /proc/net/tcp; do sleep 0.01; done"


class Branches:
    """VMs that end with the block, and their checkpoints."""

    def __init__(self, test):
        self.test = test
        self.mark = test.scratch.name  # checks that run at the same time have the same home
        self.names, self.checkpoints = [], []

    def __enter__(self):
        return self

    def __exit__(self, *_):
        for name in self.names:
            self.test.fvm("stop", name)
        for name in self.checkpoints:
            self.test.fvm("rm", name)

    def start(self, name, origin=IMAGE, options=()):
        succeeded(self.test.fvm("start", *options, origin, name))
        self.names.append(name)

    def fork(self, name, *branches, options=()):
        succeeded(self.test.fvm("fork", *options, name, *branches))
        self.names += branches

    def stop(self, name):
        succeeded(self.test.fvm("stop", name))
        self.names.remove(name)

    def checkpoint(self, name, suffix=""):
        checkpoint = f"point-{self.mark}{suffix}"
        succeeded(self.test.fvm("checkpoint", name, checkpoint))
        self.checkpoints.append(checkpoint)
        return checkpoint

    def execute(self, name, *command, **more):
        return self.test.fvm("exec", "-t", 20, name, "--", *command, **more)

    def shell(self, name, script, **more):
        return succeeded(self.execute(name, "sh", "-c", script, **more)).stdout

    def copy_program(self, name, path, target):
        script = f"cat > {target}; chmod +x {target}"
        succeeded(self.execute(name, "sh", "-c", script, stdin=path.read_bytes()))


def layer_files(test):
    directory = test.images.parent / "layers"
    return set(directory.iterdir()) if directory.exists() else set()


@check("fvm fork: files, memory and programs come along, and are separate from then on")
def check_fork(test):
    with Branches(test) as vms:
        vms.start("a")
        vms.shell("a", "echo one > /root/state; echo one > /dev/shm/state")
        vms.execute("a", "sh", "-c", f"python3 -c '{SERVER}' >/dev/null 2>&1 & {IS_LISTENING}")
        vms.fork("a", "b", "c")
        for name in ("a", "b", "c"):
            expect(vms.shell(name, "cat /root/state /dev/shm/state"), "one\none", name)
            expect(vms.execute(name, "python3", "-c", ASK).stdout, "from the original", name)
        vms.shell("b", "echo two > /root/state; echo two > /dev/shm/state")
        vms.shell("a", "echo three > /root/state; echo three > /dev/shm/state; sync")
        vms.fork("b", "d")
        wanted = {"a": "three", "b": "two", "c": "one", "d": "two"}
        found = {name: vms.shell(name, "cat /root/state /dev/shm/state") for name in wanted}
        expect(found, {name: f"{text}\n{text}" for name, text in wanted.items()})
        random = [vms.shell(name, "head -c 16 /dev/urandom | od -An -tx1") for name in wanted]
        expect(len(set(random)), 4, "different random numbers")
        clock = float(vms.shell("d", "date +%s.%N"))
        expect(abs(clock - time.time()) < 1, True, f"the clock, {clock - time.time()} s off")


@check("fvm fork: a command that is running goes on in the original and ends in the branch")
def check_fork_while_commands_run(test):
    with Branches(test) as vms:
        vms.start("a")
        with User(test, "exec", "a", "--", "sh", "-c", "read x; echo got $x") as user:
            time.sleep(0.2)
            vms.fork("a", "b")
            count = "grep -l '^sh' /proc/[0-9]*/comm 2>/dev/null | wc -l"
            deadline = time.monotonic() + 5
            while vms.shell("b", count) != "1" and time.monotonic() < deadline:
                time.sleep(0.02)
            expect(vms.shell("b", count), "1", "shells in the branch, with the one that counts")
            expect(vms.shell("a", count), "2", "shells in the original")
            user.type("this\n")
            user.wait_for("got this")


@check("fvm fork: branches may do what the original may, unless told otherwise")
def check_permissions(test):
    with Branches(test) as vms:
        vms.start("online", options=["-n", "user"])
        succeeded(vms.execute("online", "python3", "-c", CONNECT))
        vms.fork("online", "same")
        succeeded(vms.execute("same", "python3", "-c", CONNECT))
        vms.fork("online", "less", options=["-n", "none"])
        expect(vms.execute("less", "python3", "-c", CONNECT).returncode, 1, "without network")
        vms.fork("less", "still-less")
        expect(vms.execute("still-less", "python3", "-c", CONNECT).returncode, 1, "its branch")
        succeeded(vms.execute("online", "python3", "-c", CONNECT))  # was not disturbed


@check("fvm fork: allowed servers are allowed in the branch, and nothing else")
def check_allowed_servers(test):
    script = (GUESTS / "connect.py").read_text()
    targets = ["example.com:80", "www.iana.org:80"]
    with Branches(test) as vms:
        vms.start("a", options=["--allow", "example.com"])
        ask = ["python3", "-c", script, "--send", *targets]
        expect(vms.execute("a", *ask).stdout.split(), ["open", "closed"], "the original")
        vms.fork("a", "b")
        expect(vms.execute("b", *ask).stdout.split(), ["open", "closed"], "the branch")
        vms.fork("a", "c", options=["--allow", "www.iana.org"])
        expect(vms.execute("c", *ask).stdout.split(), ["closed", "open"], "another choice")
        # The routes to the allowed servers must not be in the way of a real network
        vms.fork("a", "d", options=["-n", "user"])
        succeeded(vms.execute("d", "python3", "-c", CONNECT))


@check("fvm checkpoint: VMs start from it when the original is gone")
def check_checkpoint(test):
    with Branches(test) as vms:
        vms.start("a")
        vms.shell("a", "echo one > /dev/shm/state; sleep 1000 >/dev/null 2>&1 &")
        point = vms.checkpoint("a")
        vms.shell("a", "echo two > /dev/shm/state")
        again = test.fvm("checkpoint", "a", point)
        expect((again.returncode, "already" in again.stderr), (125, True), "the same name")
        vms.stop("a")
        vms.start("b", point)
        script = "cat /dev/shm/state; grep -l sleep /proc/[0-9]*/comm | wc -l"
        expect(vms.shell("b", script), "one\n1")
        done = succeeded(test.fvm("run", point, "--", "cat", "/dev/shm/state"))
        expect(done.stdout, "one", "with fvm run")
        tree = succeeded(test.fvm("tree")).stdout
        lines = [line.strip("│├└─ ").split()[0] for line in tree.splitlines()]
        expect("(gone)" in tree and "running" in tree, True, f"states in {tree!r}")
        position = lines.index(point)
        expect(lines[position - 1 : position + 2], ["a", point, "b"], f"order in {tree!r}")
        vms.fork("b", "c")
        for name in ("b", "c"):  # still work without it
            succeeded(test.fvm("rm", point)) if name == "b" else vms.stop("b")
            expect(vms.shell("c", "cat /dev/shm/state"), "one", f"after deleting {name}")
        vms.checkpoints.clear()


@check("fvm fork: files that nobody needs are deleted", alone=True)
def check_deleting(test):
    before = layer_files(test)
    with Branches(test) as vms:
        vms.start("a")
        vms.fork("a", "b")
        vms.fork("b", "c")
        point = vms.checkpoint("c")
        expect(len(layer_files(test) - before) > 6, True, "whether there are files")
        for name in ("a", "b", "c"):
            vms.stop(name)
        expect(test.fvm("run", point, "--", "true").returncode, 0, "status with what is left")
        time.sleep(0.3)  # the end of the last VM
        succeeded(test.fvm("rm", point))
        vms.checkpoints.clear()
        expect(layer_files(test) - before, set(), "files that are left")


def progress(vms, name):
    """How far each task of rewrite_and_check.c is. Fails if it has found a problem."""
    script = "cat /dev/shm/steps; [ ! -e /dev/shm/problem ] || cat /dev/shm/problem"
    lines = vms.shell(name, script).splitlines()
    if len(lines) != 5:
        raise CheckFailed(f"{name} has damaged memory or files: {lines[5:]}")
    return [int(line) for line in lines]


def expect_progress(vms, name):
    """Until each task has come back to where it was and checked everything. Slow is fine, stuck is not."""
    begin = now = progress(vms, name)
    last_step = [time.monotonic()] * len(now)
    while any(then + steps > step for then, steps, step in zip(begin, ROUNDS, now, strict=True)):
        time.sleep(0.05)
        before, now = now, progress(vms, name)
        for task, (then, step) in enumerate(zip(before, now, strict=True)):
            if step != then:
                last_step[task] = time.monotonic()
            elif time.monotonic() - last_step[task] > 5:
                raise CheckFailed(f"task {task} in {name} is stuck: {begin}, then {now}")


@check("fvm fork: nothing gets lost while memory and disk are changing")
def check_changes_during_a_fork(test):
    with Branches(test) as vms:
        vms.start("v0")
        vms.copy_program("v0", guest_program("rewrite_and_check"), "/root/check")
        vms.shell("v0", "/root/check >/dev/null 2>&1 & until [ -e /dev/shm/steps ]; do :; done")
        for number in range(1, 6):
            vms.fork(f"v{number - 1}", f"v{number}")
            expect_progress(vms, f"v{number - 1}")
            if number > 1:
                vms.stop(f"v{number - 2}")
        expect_progress(vms, "v5")


@check("fvm fork: a VM can be forked any number of times")
def check_many_forks(test):
    """Each time adds a file, until one takes the place of all others."""
    with Branches(test) as vms:
        vms.start("first")
        write = "head -c 3M /dev/urandom > data; sha256sum data > sum; sync"
        vms.shell("first", f"for d in /root /dev/shm; do cd $d; {write}; done")
        vms.fork("first", "a")  # has these in the files that it is based on, and never changes them
        vms.stop("first")
        for number in range(MAX_LAYERS + 6):
            vms.shell("a", f"echo {number} >> /dev/shm/log")
            vms.fork("a", "b")
            if number % 10 == 0 or number > MAX_LAYERS - 6:
                lines = vms.shell("b", "cat /dev/shm/log").split()
                expect(lines, [str(i) for i in range(number + 1)], "what the branch knows")
                script = "echo 3 > /proc/sys/vm/drop_caches && cd /root && sha256sum -c sum"
                vms.shell("b", f"{script} && cd /dev/shm && sha256sum -c sum")
            vms.stop("b")


@check("fvm fork: it is all or nothing if the computer has no space left")
def check_full_disk(test):
    done = subprocess.run(
        ["unshare", "-rm", ROOT / "tests/small-fork.sh", test.programs],
        env={**os.environ, "IMAGE_DISK": str(test.disk), "SMALL_HOME": str(test.scratch / "tiny")},
        capture_output=True,
        text=True,
        timeout=60,
    )
    said = succeeded(done).stdout.splitlines()
    expect(said, ["125 good", "0 good"], f"statuses and states, with {done.stderr!r}")
    expect("No space left on device" in done.stderr, True, f"the reason in {done.stderr!r}")
