# SPDX-License-Identifier: GPL-2.0-only
"""What all parts of fvm-image need: where things are, messages, and running programs."""

import hashlib
import os
import subprocess
import sys
from pathlib import Path

# fvm-image and its modules are installed next to the other programs.
PROGRAMS = Path(__file__).absolute().parent
DOWNLOAD_TIMEOUT = 60  # seconds without any data


def data_directory():
    """The same place as in src/cli/image.c."""
    if home := os.environ.get("FVM_HOME"):
        return Path(home)
    base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    return Path(base) / "fvm"


IMAGES = data_directory() / "images"
DOWNLOADS = data_directory() / "cache"


def die(message):
    sys.exit(f"fvm image: {message}")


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
