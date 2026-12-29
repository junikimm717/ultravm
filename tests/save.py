# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm save": an image from a running VM, which may be hostile."""

import contextlib
import signal
import subprocess
import time

from harness import CheckFailed, check, expect, succeeded

SAVED = "saved-by-tests"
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
    if (test.images / f"{SAVED}.ext4").exists():
        succeeded(test.fvm("image", "rm", SAVED))


def run_saved(test, *command, options=()):
    return succeeded(test.fvm("run", *options, SAVED, "--", *command)).stdout


@check("fvm save: files and services come along, permissions do not")
def check_save(test):
    with builder(test, ["-n", "user"]) as execute:
        succeeded(execute("sh", "-c", f"{CONNECT} && echo kept > /root/kept && touch /tmp/gone"))
        script = "cat > /etc/rc.local; chmod +x /etc/rc.local"
        succeeded(execute("sh", "-c", script, stdin=RC_LOCAL.encode()))
        succeeded(test.fvm("save", "builder", SAVED))
        succeeded(execute("sh", "-c", "echo later > /root/kept; sync"))
        expect(run_saved(test, "cat", "/root/kept"), "kept")
        expect(run_saved(test, "python3", "-c", FETCH), "served", "what a service answers")
        expect(run_saved(test, "ls", "/tmp"), "", "files in /tmp")
        # What was planted in a VM without internet must not get it while the image is booted.
        expect(run_saved(test, "cat", "/root/at-boot"), "offline", "internet at boot")
        run_saved(test, "sh", "-c", CONNECT, options=["-n", "user"])  # but now, if we want
        offline = test.fvm("run", SAVED, "--", "sh", "-c", CONNECT)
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
        succeeded(test.fvm("save", "builder", SAVED))
        for message, lie in lies.items():
            fake = f"#!/usr/bin/python3\n{lie}\n".encode()
            replace = "cat > /fastvm/new; chmod +x /fastvm/new; mv /fastvm/new /fastvm/agent"
            succeeded(execute("sh", "-c", replace, stdin=fake))
            done = test.fvm("save", "builder", SAVED, timeout=20)
            expect(done.returncode, 125)
            expect(message in done.stderr, True, f"{message!r} in {done.stderr!r}")
            expect(run_saved(test, "cat", "/root/state"), "good", "what is in the old image")


@check("fvm save: a manipulated file system does no harm")
def check_save_of_a_broken_disk(test):
    with builder(test) as execute:
        succeeded(execute("dd", "if=/dev/urandom", "of=/dev/vda", "bs=4k", "count=200"))
        done = test.fvm("save", "builder", SAVED)
        expect((done.returncode != 0, "Traceback" in done.stderr), (True, False), "result")


@check("fvm save: stopping it leaves the VM usable")
def check_save_that_is_stopped(test):
    with builder(test) as execute:
        succeeded(execute("dd", "if=/dev/urandom", "of=/root/big", "bs=1M", "count=300"))
        for number in (signal.SIGKILL, signal.SIGTERM):
            saving = subprocess.Popen(
                [test.fvm_path, "save", "builder", SAVED], stderr=subprocess.PIPE, text=True
            )
            expect("copying" in saving.stderr.readline(), True, "whether it has started")
            time.sleep(0.15)
            if saving.poll() is not None:
                raise CheckFailed("it was done before we could stop it")
            saving.send_signal(number)
            saving.communicate(timeout=10)
            written = execute("sh", "-c", "echo x > /root/x; sync; cat /root/x")
            expect(written.stdout, "x", f"what can be written after {number.name}")
        expect((test.images / f"{SAVED}.ext4").exists(), False, "whether there is an image")
        expect(test.fvm("save", "-t", "0.2", "builder", SAVED).returncode, 124, "with a time limit")
        succeeded(execute("sh", "-c", "echo x > /root/x; sync"))
