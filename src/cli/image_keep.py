# SPDX-License-Identifier: GPL-2.0-only
"""Makes and deletes VMs that keep their disk. src/cli/kept.c says how they work."""

import fcntl
import os
import shutil

from image_common import VMS, die, persist, say, work_directory
from image_disk import copy_disk, current_key, has_current_snapshot, make_snapshot
from image_store import Image, check_name, find_image, recipe_without_base


def share_file(path, target):
    """Not every file system can have two names for a file."""
    try:
        os.link(path, target)
    except OSError:
        shutil.copyfile(path, target)
        target.chmod(0o600)


def keep(options):
    check_name(options.name, "VM")
    image, vm = find_image(options.image), Image(options.name, VMS)
    with vm.locked(), work_directory() as work:
        if vm.disk.exists():
            die(f"there already is a VM named {vm.name}")
        with image.locked():
            say(f"copying the disk of {image.name}")
            # With the same time of change, by which fastvm recognises the disk of a snapshot
            copy_disk(image.disk, work / "disk", "--preserve=timestamps")
            origin = f"# A VM of the image {image.name}"
            (work / "recipe").write_text(recipe_without_base(image.recipe, origin))
            is_ready = has_current_snapshot(image)
            vm.remove_snapshot()
            if is_ready:
                share_file(image.snapshot, vm.snapshot)
        os.replace(work / "recipe", vm.recipe)
        persist(work / "disk")
        os.replace(work / "disk", vm.disk)  # last, because the VM exists from here on
        persist(VMS)
        if is_ready:
            vm.key.write_bytes(current_key(vm))


def prepare(options):
    make_snapshot(Image(options.name, VMS))


def forget(options):
    vm = Image(options.name, VMS)
    with vm.locked():
        if not vm.disk.exists():
            die(f"there is no VM named {vm.name} (to see all: fvm ls)")
        with open(vm.disk, "rb") as disk:
            try:
                fcntl.flock(disk, fcntl.LOCK_EX | fcntl.LOCK_NB)  # fastvm holds this
            except BlockingIOError:
                die(f"{vm.name} is running (to stop it: fvm stop {vm.name})")
            vm.remove_snapshot()
            vm.disk.unlink()
            vm.recipe.unlink(missing_ok=True)
