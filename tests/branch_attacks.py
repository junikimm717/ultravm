# SPDX-License-Identifier: GPL-2.0-only
"""Attacks on "fvm fork" and "fvm checkpoint".

The first ones only need root in the VM. For the others, a guest would have to break out of its VM
and take over fastvm. What it writes then becomes the start of other VMs, so it must not get more
through them than it has.
"""

import array
import contextlib
import os
import pathlib
import socket
import struct
import threading

from branches import Branches
from harness import CheckFailed, check, expect, succeeded

RAM_SIZE_OFFSET = 72  # in struct snapshot_start
FORK_FILE = "/sys/kernel/fastvm/fork"
LIES = ("keep the file", "a file of the host", "a file of another VM", "no files", "too many files")


@check("attack on fvm fork: a guest cannot save itself when nobody wants that")
def check_uninvited(test):
    with Branches(test) as vms:
        vms.start("a")
        for _ in range(3):
            expect(vms.execute("a", "sh", "-c", f"echo 1 > {FORK_FILE}").returncode, 1, "status")
        vms.fork("a", "b")  # and it still works
        vms.shell("b", "true")


@check("attack on fvm fork: a guest that does not take part only harms itself")
def check_agent_that_refuses(test):
    with Branches(test) as vms:
        vms.start("a")
        vms.shell("a", "cp /fastvm/agent /root/agent")
        refusals = {"exit 1": "agent", "exit 0": "too long", "sleep 9": "too long"}
        for refusal, message in refusals.items():
            fake = f"#!/bin/sh\n{refusal}\n".encode()
            replace = "cat > /fastvm/new; chmod +x /fastvm/new; mv /fastvm/new /fastvm/agent"
            succeeded(vms.execute("a", "sh", "-c", replace, stdin=fake))
            done = test.fvm("fork", "-t", "0.3", "a", "b")
            expect((done.returncode, message in done.stderr), (125, True), done.stderr)
        vms.shell("a", "mv /root/agent /fastvm/agent")
        vms.fork("a", "b")
        vms.shell("b", "true")


class FakeHypervisor:
    """Answers "fvm fork" in the place of fastvm, as one could that was taken over."""

    def __init__(self, test, name, lie, foreign):
        self.path = test.scratch / f"fvm/{name}.fork"
        self.own_layer = (test.scratch / f"fvm/{name}.origin").read_text()
        self.lie, self.foreign, self.kept = lie, foreign, []
        self.path.unlink()
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(self.path))
        self.listener.listen()

    def first_file(self):
        lines = dict(line.split(" ", 1) for line in reversed(self.own_layer.splitlines()))
        return lines["file"]

    def serve(self):
        client, _ = self.listener.accept()
        with client:
            name, control, *_ = client.recvmsg(5000, socket.CMSG_SPACE(8))
            files = array.array("i", control[0][2][:8])
            client.sendall(b"ready\n")
            os.write(files[0], b"anything")
            if self.lie == "keep the file":
                self.kept.append(os.dup(files[0]))
            for file in files:
                os.close(file)
            listed = {
                "a file of the host": [self.first_file(), "/etc/passwd"],
                "a file of another VM": [self.first_file(), self.foreign],
                "no files": [],
                "too many files": [self.first_file()] * 70,
            }.get(self.lie, [self.first_file()])
            client.sendall("\n".join(["saved", *listed, name.decode(), ""]).encode())

    def close(self):
        self.listener.close()
        for file in self.kept:
            os.close(file)


def fork_with_lie(test, vms, lie, foreign):
    fake = FakeHypervisor(test, "a", lie, foreign)
    thread = threading.Thread(target=fake.serve)
    thread.start()
    done = test.fvm("fork", "a", "b")
    thread.join(timeout=10)
    fake.close()
    expect(done.returncode, 125, f"status with '{lie}'")
    return done.stderr


@check("attack on fvm fork: a hypervisor that was taken over cannot name files or keep one open")
def check_lies(test):
    with Branches(test) as vms:
        vms.start("a")
        vms.start("other")
        point = vms.checkpoint("other")
        foreign = (test.images.parent / "checkpoints" / point).read_text().strip()
        # The guest is on its side, and says that everything went well
        script = "#!/bin/sh\nexit 0\n"
        replace = "cat > /fastvm/new; chmod +x /fastvm/new; mv /fastvm/new /fastvm/agent"
        succeeded(vms.execute("a", "sh", "-c", replace, stdin=script.encode()))
        for lie in LIES:
            message = fork_with_lie(test, vms, lie, foreign)
            wanted = "still has the new file open" if lie == LIES[0] else "files that it does not"
            expect(wanted in message, True, f"{lie}: explanation in {message!r}")
        # Without a lie, the only problem is that the file is no snapshot
        message = fork_with_lie(test, vms, "none", foreign)
        expect("is not a complete snapshot" in message, True, f"in {message!r}")


@contextlib.contextmanager
def changed(path, offset, data):
    """Changes bytes of a file, without a new time of change."""
    status = path.stat()
    with open(path, "r+b", buffering=0) as file:
        old = os.pread(file.fileno(), len(data), offset)
        os.pwrite(file.fileno(), data, offset)
        os.utime(path, ns=(status.st_atime_ns, status.st_mtime_ns))
        yield
        os.pwrite(file.fileno(), old, offset)
        os.utime(path, ns=(status.st_atime_ns, status.st_mtime_ns))


@check("attack on fvm checkpoint: a manipulated file cannot give a VM other disks or more memory")
def check_manipulated_checkpoint(test):
    secret = test.scratch / "secret"
    secret.write_text("a file of the host " * 60000)
    with Branches(test) as vms:
        vms.start("a")
        layer = pathlib.Path(
            (test.images.parent / "checkpoints" / vms.checkpoint("a")).read_text().strip()
        )
        point = vms.checkpoints[0]
        disk = str(test.disk).encode()
        offset = find_in_header(layer, disk)
        with changed(layer, offset, str(secret).encode().ljust(len(disk) + 1, b"\0")):
            done = succeeded(test.fvm("run", point, "--", "head", "-c", "99", "/dev/vda"))
            expect("of the host" in done.stdout, False, "whether the VM sees the file")
        with changed(layer, RAM_SIZE_OFFSET, struct.pack("<Q", 64 << 30)):
            done = test.fvm("run", "-q", "0", point, "--", "true")
            expect((done.returncode, "another size" in done.stderr), (125, True), done.stderr)
        succeeded(test.fvm("run", point, "--", "true"))


def find_in_header(layer, text):
    with open(layer, "rb") as file:
        header = file.read(4 << 20)
    if header.count(text) != 1:
        raise CheckFailed(f"the path of the disk is {header.count(text)} times in the header")
    return header.index(text)
