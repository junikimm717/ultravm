# SPDX-License-Identifier: GPL-2.0-only
"""Helpers for tests/run.py: calling fvm, booting VMs without its agent, tracking processes."""

import contextlib
import ctypes
import fcntl
import os
import pathlib
import shutil
import signal
import subprocess
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
GUESTS = ROOT / "tests/guests"
IMAGE = "test"
CONSOLE = "console=ttyS0 quiet reboot=t panic=-1"
PR_SET_CHILD_SUBREAPER = 36
CHECKS = []  # what tests/run.py runs, as (name, function, whether it has to run alone)


def check(name, alone=False):
    """Register a function as a check. It gets a Tester, and raises CheckFailed if it fails.

    Others run at the same time, unless it changes what all of them use: the test image.
    """

    def register(function):
        CHECKS.append((name, function, alone))
        return function

    return register


class CheckFailed(Exception):
    """A check did not get the result it wants. The message says what it got."""


def expect(actual, wanted, what="result"):
    if actual != wanted:
        raise CheckFailed(f"{what}: expected {wanted!r}, got {actual!r}")


def adopt_orphans():
    """Become the parent of VMs whose fvm has exited, to tell them from other people's."""
    if ctypes.CDLL(None, use_errno=True).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0):
        raise OSError(ctypes.get_errno(), "prctl(PR_SET_CHILD_SUBREAPER)")


def running_children():
    """Child processes that still run, as {pid: name}."""
    children = {}
    for status in pathlib.Path("/proc").glob("[0-9]*/stat"):
        with contextlib.suppress(OSError):
            name, fields = status.read_text().split("(", 1)[1].rsplit(")", 1)
            state, parent = fields.split()[:2]
            if int(parent) == os.getpid() and state != "Z":
                children[int(status.parent.name)] = name
    return children


def wait_until_no_children(seconds):
    """Give VMs that were told to stop time to do so. Returns those that did not."""
    deadline = time.monotonic() + seconds
    while (children := running_children()) and time.monotonic() < deadline:
        time.sleep(0.05)
    return children


class Tester:
    """The fvm under test, its image, and a scratch directory."""

    def __init__(self, fvm, scratch):
        self.fvm_path = pathlib.Path(fvm).resolve()
        self.programs = self.fvm_path.parent
        self.scratch = pathlib.Path(scratch)
        home = os.environ.setdefault("FVM_HOME", str(ROOT / "build/test-home"))
        self.images = pathlib.Path(home).resolve() / "images"
        # Names of running VMs live here: ours must not clash with the user's.
        os.environ["XDG_RUNTIME_DIR"] = str(self.scratch)
        self.runtime = self.scratch / "fvm"  # what fvm keeps there
        # The user's limits must not hold up the tests, nor the other way round.
        os.environ["XDG_CONFIG_HOME"] = str(self.scratch / "config")

    def image_file(self, extension, name=IMAGE):
        """A file of the image that has this name now."""
        current = (self.images.parent / "names" / name).read_text().split()[0]
        return self.images / f"{current}.{extension}"

    @property
    def disk(self):
        return self.image_file("ext4")

    def lock_images(self):
        """Wait for other test runs with the same images. Keep the returned file open."""
        self.images.mkdir(mode=0o700, parents=True, exist_ok=True)
        lock = open(self.images.parent / "tests.lock", "w")
        fcntl.flock(lock, fcntl.LOCK_EX)
        return lock

    def prepare_image(self):
        """Build the image if it is missing, and its snapshot if it does not fit this fvm."""
        if self.fvm("image", "id", IMAGE).returncode:
            subprocess.run(
                [self.fvm_path, "image", "build", IMAGE, ROOT / "images" / IMAGE], check=True
            )
        subprocess.run([self.fvm_path, "run", IMAGE, "--", "true"], check=True)

    def fvm(self, *arguments, stdin=b"", timeout=60, environment=None):
        """Run fvm to its end. Output is decoded, and stripped of the last newline."""
        command = [str(self.fvm_path), *map(str, arguments)]
        try:
            done = subprocess.run(
                command,
                input=stdin,
                capture_output=True,
                timeout=timeout,
                env={**os.environ, **(environment or {})},
            )
        except subprocess.TimeoutExpired as error:
            said = (error.stderr or b"").decode(errors="replace")[-300:]
            raise CheckFailed(
                f"fvm {arguments[0]} did not finish in {timeout} s, but said {said!r}"
            ) from None
        done.stdout = done.stdout.decode(errors="replace").removesuffix("\n")
        done.stderr = done.stderr.decode(errors="replace").removesuffix("\n")
        return done

    def run(self, *command, options=(), **more):
        """Run a command in a fresh VM."""
        return self.fvm("run", *options, IMAGE, "--", *command, **more)

    def output(self, *command, options=(), **more):
        """Run a command that must succeed in a fresh VM, and return what it prints."""
        return succeeded(self.run(*command, options=options, **more)).stdout

    @contextlib.contextmanager
    def started(self, name, options=()):
        """A VM that stays while the block runs. Gives a function that runs commands in it."""
        succeeded(self.fvm("start", *options, IMAGE, name, timeout=20))
        try:
            yield lambda *command, **more: self.fvm("exec", "-t", 20, name, "--", *command, **more)
        finally:
            self.fvm("stop", name)

    def copy_disk(self):
        """A disk of our own, for VMs that take a snapshot: those may not use a shared one."""
        copy = self.scratch / "disk.ext4"
        if not copy.exists():
            subprocess.run(["cp", "--reflink=auto", "--sparse=always", self.disk, copy], check=True)
            copy.chmod(0o600)
        return copy

    def boot_command(self, script, *options, disk=None, interpreter="bash", arguments=""):
        """Command line of a VM that has no agent and runs a script from tests/guests instead."""
        # Linux hands words that it does not know, like the script's, on to the first program.
        program = f"init=/usr/bin/{interpreter} /dev/vdb {arguments}"
        return [
            str(self.programs / "fastvm"),
            *("-k", str(self.programs / "vmlinux")),
            *("-d", str(disk) if disk else f"{self.disk},cow"),
            *("-d", f"{self.script_disk(script)},ro"),
            *("-a", f"{CONSOLE} root=/dev/vda rw {program}"),
            *map(str, options),
        ]

    def script_disk(self, script):
        """The script as a disk, padded with empty lines: interpreters can read it from there."""
        text = (GUESTS / script).read_bytes()
        disk = self.scratch / f"{script}.disk"
        disk.write_bytes(text + b"\n" * (-len(text) % 4096))
        return disk


def guest_program(name):
    """Build one of the test programs in the Makefile, and return its path."""
    program = f"build/tests/{name}"
    subprocess.run(["make", "-s", "-C", ROOT, program], check=True)
    return ROOT / program


def succeeded(done):
    if done.returncode:
        raise CheckFailed(f"exit status {done.returncode}: {(done.stderr or done.stdout)[-300:]}")
    return done


def console(command, timeout, status=0):
    """Run a VM until it ends by itself, and return the lines on its console."""
    try:
        done = subprocess.run(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as error:
        tail = (error.stdout or b"").decode(errors="replace")[-300:]
        raise CheckFailed(f"the VM did not end in {timeout} s; its console: {tail!r}") from None
    lines = done.stdout.decode(errors="replace").splitlines()
    if done.returncode != status:
        raise CheckFailed(f"the VM ended with status {done.returncode}: {lines[-5:]}")
    return lines


def values(lines, label):
    """What follows "LABEL " on the console lines that start with it."""
    return [line[len(label) + 1 :] for line in lines if line.startswith(label + " ")]


def missing_requirements():
    """What this machine lacks for the tests, as messages."""
    if not os.access("/dev/kvm", os.R_OK | os.W_OK):
        yield "no access to /dev/kvm: turn on virtualization, or join the group that owns it"
    for program in ("passt", "gcc", "make", "unshare", "ip"):
        if not shutil.which(program):
            yield f"{program} is not installed"


def kill_children():
    for pid in running_children():
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, signal.SIGKILL)
