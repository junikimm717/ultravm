# SPDX-License-Identifier: GPL-2.0-only
"""Receives the disk of a running VM, for "fvm save". src/agent/disk_format.h describes the format.

It comes from the VM, so it may contain anything. We only store it: nothing on this computer looks
at the file system on it."""

import re
import struct

from image_common import die

BLOCK_SIZE = 65536
END = 0xFFFFFFFFFFFFFFFF


def read_exactly(stream, size):
    data = stream.read(size)
    if len(data) != size:
        die("the VM did not send its whole disk")
    return data


def receive_disk(stream, path, wanted_size):
    """The numbers of the blocks have to go up, so that the VM cannot keep us busy forever."""
    (size,) = struct.unpack("<Q", read_exactly(stream, 8))
    if size != wanted_size:
        die("the disk of the VM has another size than its image; has the image been built again?")
    next_number = 0
    with open(path, "wb") as disk:
        while True:
            (number,) = struct.unpack("<Q", read_exactly(stream, 8))
            if number == END:
                break
            if number < next_number or number * BLOCK_SIZE >= size:
                die("the VM sent something else than its disk")
            disk.seek(number * BLOCK_SIZE)
            disk.write(read_exactly(stream, BLOCK_SIZE))
            next_number = number + 1
        disk.truncate(size)


def recipe_of_saved(original):
    """Memory and CPUs are as before, but no recipe leads to this disk."""
    text = re.sub(r"(?m)^\s*base\s*=.*\n?", "", original.read_text())
    return f"# Saved from a VM of the image {original.stem}\n{text}"
