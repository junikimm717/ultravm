# SPDX-License-Identifier: GPL-2.0-only
"""What all parts of fvm-image need: where things are, messages, and running programs."""

import contextlib
import fcntl
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# fvm-image and its modules are installed next to the other programs.
PROGRAMS = Path(__file__).absolute().parent
DOWNLOAD_TIMEOUT = 60  # seconds without any data


def die(message):
    sys.exit(f"fvm image: {message}")


# fvm decides where that is, see src/cli/home.c.
if "FVM_HOME" not in os.environ:
    die("run this as: fvm image")
HOME = Path(os.environ["FVM_HOME"]).absolute()
IMAGES = HOME / "images"
VMS = HOME / "vms"
DOWNLOADS = HOME / "cache"
WORK = HOME / "work"


def say(message):
    print(f"fvm image: {message}", file=sys.stderr, flush=True)


def run(*command, **options):
    """Run a program that has to succeed."""
    try:
        return subprocess.run(command, check=True, **options)
    except FileNotFoundError:
        die(f"{command[0]} is needed but not installed")
    except subprocess.CalledProcessError as error:
        die(f"{command[0]} failed (exit status {error.returncode})")


def sha256_of(path):
    with open(path, "rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def persist(path):
    """Wait until a file or directory would survive a power failure."""
    descriptor = os.open(path, os.O_RDONLY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


@contextlib.contextmanager
def locked_directory(path, kind=fcntl.LOCK_EX):
    """The lock ends with the block, or with this process."""
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    directory = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(directory, kind)
        yield
    finally:
        os.close(directory)


def remove_abandoned_work():
    """Delete what is left of processes that were killed. The others have locked theirs."""
    for path in WORK.iterdir():
        # Its owner may finish and delete it at any moment
        with contextlib.suppress(FileNotFoundError, BlockingIOError):
            directory = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
            try:
                fcntl.flock(directory, fcntl.LOCK_EX | fcntl.LOCK_NB)
                shutil.rmtree(path, ignore_errors=True)
            finally:
                os.close(directory)


@contextlib.contextmanager
def work_directory():
    """A directory for unfinished files, from where they can be renamed to their place."""
    with contextlib.ExitStack() as stack:
        with locked_directory(WORK):  # nobody removes ours before it is locked
            remove_abandoned_work()
            path = stack.enter_context(
                tempfile.TemporaryDirectory(dir=WORK, ignore_cleanup_errors=True)
            )
            stack.enter_context(locked_directory(Path(path)))
        yield Path(path)
