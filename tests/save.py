# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm save": an image from a running VM, which may be hostile."""

import contextlib
import signal
import subprocess
import time

from harness import IMAGE, CheckFailed, check, expect, succeeded

CONNECT = "python3 -c 'import socket; socket.create_connection((\"1.1.1.1\", 443), 3)'"
RC_LOCAL = f"""#!/bin/sh
if {CONNECT}; then echo online; else echo offline; fi > /root/at-boot
exec python3 -c '
import socket
server = socket.create_server(("127.0.0.1", 8000))
while True: server.accept()[0].sendall(b"served")'
"""
FETCH = "import socket; print(socket.create_connection(('127.0.0.1', 8000)).recv(99).decode())"


@contextlib.contextmanager
def builder(test, options=()):
    """A VM to save. Afterwards the image is deleted."""
    with test.started("builder", options) as execute:
        yield execute
    if (test.images / f"{saved(test)}.ext4").exists():
        succeeded(test.fvm("image", "rm", saved(test)))


def saved(test):
    """The name for the image: the directory is shared with checks that run at the same time."""
    return f"saved-{test.scratch.name}"


def replace_agent(execute, script):
    """From now on, "fvm save" gets what this writes instead of the disk."""
    fake = f"#!/usr/bin/python3\n{script}\n".encode()
    replace = "cat > /fastvm/new; chmod +x /fastvm/new; mv /fastvm/new /fastvm/agent"
    succeeded(execute("sh", "-c", replace, stdin=fake))


def run_saved(test, *command, options=()):
    return succeeded(test.fvm("run", *options, saved(test), "--", *command)).stdout


@check("fvm save: files and services come along, permissions do not")
def check_save(test):
    with builder(test, ["-n", "user"]) as execute:
        succeeded(execute("sh", "-c", f"{CONNECT} && echo kept > /root/kept && touch /tmp/gone"))
        script = "cat > /etc/rc.local; chmod +x /etc/rc.local"
        succeeded(execute("sh", "-c", script, stdin=RC_LOCAL.encode()))
        succeeded(test.fvm("save", "builder", saved(test)))
        ids = [succeeded(test.fvm("image", "id", name)).stdout for name in (IMAGE, saved(test))]
        expect(ids[0] != ids[1], True, "the saved image has an ID of its own")
        succeeded(execute("sh", "-c", "echo later > /root/kept; sync"))
        expect(run_saved(test, "cat", "/root/kept"), "kept")
        expect(run_saved(test, "python3", "-c", FETCH), "served", "what a service answers")
        expect(run_saved(test, "ls", "/tmp"), "", "files in /tmp")
        # What was planted in a VM without internet must not get it while the image is booted.
        expect(run_saved(test, "cat", "/root/at-boot"), "offline", "internet at boot")
        run_saved(test, "sh", "-c", CONNECT, options=["-n", "user"])  # but now, if we want
        offline = test.fvm("run", saved(test), "--", "sh", "-c", CONNECT)
        expect(offline.returncode, 1, "status of a connection without -n")


@check("fvm save: a VM that lies does not get far")
def check_save_of_a_hostile_vm(test):
    size = (test.images / "test.ext4").stat().st_size
    header = f"import struct, sys; w = sys.stdout.buffer.write; w(struct.pack('<Q', {size}))\n"
    block = "w(struct.pack('<Q', {}) + b'x' * 65536)\n"
    lies = {
        "another size": "import sys; sys.stdout.buffer.write(b'\\xff' * 8)",
        "did not send its whole": header + block.format(0),
        "something else than": header + block.format(size // 65536),
        "else than its disk": header + "while True: " + block.format(1),
        "has another size": "import os; os.write(1, os.urandom(1 << 20))",
    }
    with builder(test) as execute:
        succeeded(execute("sh", "-c", "echo good > /root/state"))
        succeeded(test.fvm("save", "builder", saved(test)))
        for message, lie in lies.items():
            replace_agent(execute, lie)
            done = test.fvm("save", "builder", saved(test), timeout=20)
            expect(done.returncode, 125)
            expect(message in done.stderr, True, f"{message!r} in {done.stderr!r}")
            expect(run_saved(test, "cat", "/root/state"), "good", "what is in the old image")
        # This one is a disk, but a broken one. Nothing here may look at it, only the new VM.
        replace_agent(execute, header + block.format(0) + "w(b'\\xff' * 8)")
        done = test.fvm("save", "builder", saved(test))
        expect((done.returncode, "Traceback" in done.stderr), (125, False), "a broken disk")


@check("fvm save: stopping it leaves the VM usable")
def check_save_that_is_stopped(test):
    with builder(test) as execute:
        succeeded(execute("dd", "if=/dev/urandom", "of=/root/big", "bs=1M", "count=300"))
        for number in (signal.SIGKILL, signal.SIGTERM):
            saving = subprocess.Popen(
                [test.fvm_path, "save", "builder", saved(test)], stderr=subprocess.PIPE, text=True
            )
            expect("copying" in saving.stderr.readline(), True, "whether it has started")
            time.sleep(0.15)
            if saving.poll() is not None:
                raise CheckFailed("it was done before we could stop it")
            saving.send_signal(number)
            saving.communicate(timeout=10)
            written = execute("sh", "-c", "echo x > /root/x; sync; cat /root/x")
            expect(written.stdout, "x", f"what can be written after {number.name}")
        expect((test.images / f"{saved(test)}.ext4").exists(), False, "whether there is an image")
        expect(
            test.fvm("save", "-t", "0.2", "builder", saved(test)).returncode,
            124,
            "with a time limit",
        )
        succeeded(execute("sh", "-c", "echo x > /root/x; sync"))


@check("fvm save: neither stopping it early nor another one at the same time freezes the VM")
def check_early_stops_and_two_at_once(test):
    with builder(test) as execute:
        succeeded(execute("dd", "if=/dev/urandom", "of=/root/big", "bs=1M", "count=200"))
        for limit in (0.01, 0.02, 0.03, 0.05, 0.08):  # while it only begins to stop all writing
            done = test.fvm("save", "-t", limit, "builder", saved(test))
            expect(done.returncode, 124, f"status after {limit} s: {done.stderr}")
        names = [saved(test) + suffix for suffix in ("", "-2")]
        saving = [
            subprocess.Popen([test.fvm_path, "save", "builder", name], stderr=subprocess.DEVNULL)
            for name in names
        ]
        for process in saving:
            expect(process.wait(timeout=20), 0, "status of two at once")
        succeeded(execute("sh", "-c", "echo x > /root/x; sync"))
        sums = {test.fvm("run", name, "--", "sha256sum", "/root/big").stdout for name in names}
        expect(sums, {execute("sha256sum", "/root/big").stdout}, "contents of the images")
        succeeded(test.fvm("image", "rm", names[1]))
