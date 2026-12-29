# SPDX-License-Identifier: GPL-2.0-only
"""Checks of VMs that keep their disk: "fvm start --keep"."""

import contextlib
import os
import pathlib
import signal
import time

from harness import IMAGE, CheckFailed, check, expect, succeeded
from terminal import User

SAVES_WHEN_ASKED_TO_END = """
trap 'sleep 0.3; echo saved > /root/state; exit' TERM
while true; do sleep 0.05; done
"""


@contextlib.contextmanager
def kept(test, image=IMAGE, options=()):
    """A running VM that keeps its disk. Gives its name and a function that runs commands in it.

    The name is one of a kind: others use the same directory for such VMs.
    """
    name = f"kept-{test.scratch.name}"
    succeeded(test.fvm("start", "--keep", *options, image, name))
    try:
        yield (
            name,
            lambda *command, **more: test.fvm("exec", "-t", 20, name, "--", *command, **more),
        )
    finally:
        with contextlib.suppress(CheckFailed):
            test.fvm("stop", name)
        succeeded(test.fvm("rm", name))
        for path in vm_files(test, name):
            path.unlink()  # only the lock


def vm_files(test, name):
    return list((test.images.parent / "vms").glob(f"{name}.*"))


def state_of(test, name):
    lines = succeeded(test.fvm("ls")).stdout.splitlines()
    return [line.split("\t")[1] for line in lines if line.split("\t")[0] == name]


def switch_off(test, name):
    """End the VM without any warning, like a power failure would."""
    os.kill(int((test.scratch / f"fvm/{name}.pid").read_text()), signal.SIGKILL)
    deadline = time.monotonic() + 5
    while state_of(test, name) != ["stopped, kept"] and time.monotonic() < deadline:
        time.sleep(0.01)


@check("fvm start --keep: the disk is still there after stopping")
def check_keep(test):
    with kept(test) as (name, execute):
        succeeded(execute("sh", "-c", "echo one > /root/state; touch /tmp/gone"))
        expect(state_of(test, name), ["running, kept"])
        succeeded(test.fvm("stop", name))
        expect(state_of(test, name), ["stopped, kept"])
        again = succeeded(test.fvm("start", name))
        expect(again.stderr, "", "messages, as if there was still something to prepare")
        expect(execute("cat", "/root/state").stdout, "one")
        expect(execute("ls", "/tmp").stdout, "", "files in /tmp")
        # Everybody else still gets the image as it was
        expect(test.run("cat", "/root/state").returncode, 1, "status in a VM of the image")


@check("fvm start --keep: what was written survives a sudden end")
def check_sudden_end(test):
    with kept(test) as (name, execute):
        # The first snapshot shares its content with the image, later ones do not
        for text in ("one", "two"):
            succeeded(execute("sh", "-c", f"echo {text} >> /root/state; sync"))
            left = [path for path in vm_files(test, name) if path.suffix in (".key", ".snap")]
            expect(left, [], "files that say the old snapshot is still good")
            switch_off(test, name)
            succeeded(test.fvm("start", name))
        expect(execute("cat", "/root/state").stdout, "one\ntwo")
        errors = "dmesg | grep -i 'ext4.*error' || true"
        expect(execute("sh", "-c", errors).stdout, "", "complaints about the file system")


@check("fvm start --keep: programs can save their data, but not hold up the end")
def check_programs_at_the_end(test):
    with kept(test) as (name, execute):
        succeeded(execute("sh", "-c", f"({SAVES_WHEN_ASKED_TO_END}) >/dev/null 2>&1 &"))
        with User(test, "exec", name) as user:
            user.type("echo re''ady\n")
            user.wait_for("ready")
            begin = time.monotonic()
            succeeded(test.fvm("stop", name))
            if time.monotonic() - begin > 9:
                raise CheckFailed("the open shell held it up")
        succeeded(test.fvm("start", name))
        expect(execute("cat", "/root/state").stdout, "saved")


@check("fvm start --keep: a full disk can still be used")
def check_full_disk(test):
    limit = ["-q", 1024]  # the size that it has: without this it would grow
    with kept(test, options=limit) as (name, execute):
        fill = "cat /dev/zero > /root/big; cat /dev/zero > /root/rest; sync; df / | tail -1"
        full = execute("sh", "-c", fill, timeout=60)
        expect(full.stdout.split()[3:5], ["0", "100%"], "free space")
        # As after an update of fvm: there is a new version to put on the disk
        succeeded(execute("sh", "-c", "head -c 9000 /fastvm/agent > /fastvm/init"))
        switch_off(test, name)
        succeeded(test.fvm("start", *limit, name))
        succeeded(execute("sh", "-c", "rm /root/big /root/rest; echo x > /root/x; sync"))


@check("fvm start --keep: only one VM uses the disk, and it is only deleted when unused")
def check_one_user(test):
    with kept(test) as (name, execute):
        other = test.scratch / "other"
        other.mkdir(mode=0o700)
        # Somebody who does not see that it is running, such as after logging in another way
        elsewhere = {"XDG_RUNTIME_DIR": str(other)}
        for command in (["start", name], ["rm", name]):
            done = test.fvm(*command, environment=elsewhere)
            expect(done.returncode, 125, f"status of {command[0]}")
            is_explained = "in use" in done.stderr or "is running" in done.stderr
            expect(is_explained, True, f"explanation in {done.stderr!r}")
        succeeded(execute("sh", "-c", "echo x > /root/x; sync; cat /root/x"))
        for arguments in (["--keep", IMAGE, name], [IMAGE, name], [name]):
            expect(test.fvm("start", *arguments).returncode, 125, f"start {arguments}")


@check("fvm start --keep: it needs neither its image nor the directory it was made in")
def check_independence(test):
    copy = f"copy-{test.scratch.name}"
    with test.started("source"):
        succeeded(test.fvm("save", "source", copy))
    with kept(test, copy) as (name, execute):
        succeeded(test.fvm("image", "rm", copy))
        (test.images / f"{copy}.lock").unlink()
        succeeded(execute("sh", "-c", "echo x > /root/x"))
        # The home of the VM is remembered, whatever is set now
        succeeded(test.fvm("stop", name, environment={"FVM_HOME": str(test.scratch / "nothing")}))
        expect(pathlib.Path(test.scratch / "nothing").exists(), False, "another home")
        succeeded(test.fvm("start", name))
        expect(execute("cat", "/root/x").stdout, "x")
