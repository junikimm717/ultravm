# SPDX-License-Identifier: GPL-2.0-only
"""Where images are, what they are called, and when they are deleted.

An image never changes its content, and has an ID that no other one has. Exporting and importing
keeps the ID. A name is a file that says which image it means now, and which one it meant before.

Whoever uses an image holds a lock on its recipe: a running VM, a swarm, or one of our commands.
Images without a name are deleted, unless somebody holds them. Everything that changes a name does
that at its end, so there is no program that has to run for it.
"""

import contextlib
import fcntl
import os
import re
import secrets

from image_common import HOME, IMAGES, die, locked_directory, persist

NAMES = HOME / "names"  # locked while names change, and while images appear or are deleted
ID = r"[0-9a-f]{12}"
NEW_NAME = NAMES / ".new"
HELD = {}  # open recipes by ID. Python would close them, and so end the lock, if we had none


class Image:
    """The files of one image, see the top of fvm-image. Those in VMS belong to a single VM."""

    def __init__(self, stem, directory=IMAGES, label=None):
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.name = label or stem  # for messages
        self.id = stem
        self.is_shared = directory == IMAGES
        self.disk = directory / f"{stem}.ext4"
        self.snapshot = directory / f"{stem}.snap"
        self.key = directory / f"{stem}.key"
        self.recipe = directory / f"{stem}.recipe"
        self.lock = directory / f"{stem}.lock"

    def remove_snapshot(self):
        # The key first: whoever finds it uses the snapshot, and otherwise waits for the lock
        self.key.unlink(missing_ok=True)
        self.snapshot.unlink(missing_ok=True)

    @contextlib.contextmanager
    def locked(self):
        """While the block runs, nobody else changes the files. Others wait here."""
        with open(self.lock, "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            yield

    def hold(self):
        """Keep it from being deleted, until release() or the end of this process.

        Returns whether it still exists.
        """
        try:
            recipe = open(self.recipe)
        except FileNotFoundError:
            return False
        fcntl.flock(recipe, fcntl.LOCK_SH)
        HELD[self.id] = recipe
        return self.disk.exists()

    def release(self):
        HELD.pop(self.id).close()

    @contextlib.contextmanager
    def unused(self):
        """Gives whether nobody holds it. Nobody can start to while the block runs."""
        with contextlib.ExitStack() as stack:
            is_unused = True
            with contextlib.suppress(FileNotFoundError):
                recipe = stack.enter_context(open(self.recipe))
                try:
                    fcntl.flock(recipe, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    is_unused = False
            yield is_unused


def check_name(name, kind="image"):
    if not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,60}", name):
        die(f"{name!r} cannot be the name of an {kind}: use letters, digits and _ . -")
    if re.fullmatch(ID, name):
        die(f"{name!r} cannot be a name, because it looks like the ID of an image")


# ---- Recipes


def read_recipe(path):
    recipe = {"size": "8G", "memory": "4096", "cpus": "4"}
    for line in path.read_text().splitlines():
        line = line.split("#")[0].strip()
        if line:
            key, _, value = line.partition("=")
            recipe[key.strip()] = value.strip()
    if not re.fullmatch(r"\d+[MG]", recipe["size"]):
        die(f"{path}: size must be a number followed by M or G, such as 8G")
    if not recipe["memory"].isdigit():
        die(f"{path}: memory must be a number of MiB, such as 4096")
    if not recipe["cpus"].isdigit():
        die(f"{path}: cpus must be a number, such as 4")
    return recipe


def without(key, recipe):
    return re.sub(rf"(?m)^\s*{key}\s*=.*\n?", "", recipe)


def recipe_without_base(path, origin):
    """For a disk that this recipe does not lead to: only how much memory and how many CPUs."""
    return f"{origin}\n{without('base', without('id', path.read_text()))}"


def ensure_id(recipe):
    """Returns the ID in the recipe, after adding a new one if there is none."""
    image_id = read_recipe(recipe).get("id", "")
    if not re.fullmatch(ID, image_id):
        image_id = secrets.token_hex(6)
        text = without("id", recipe.read_text()).rstrip("\n")
        recipe.write_text(f"{text}\nid = {image_id}\n")
    return image_id


# ---- Names


def read_name(name):
    """The IDs of the current image and, if there is one, the previous image."""
    try:
        return (NAMES / name).read_text().split()
    except FileNotFoundError:
        return []


def write_name(name, ids):
    NEW_NAME.write_text(" ".join(ids) + "\n")
    persist(NEW_NAME)
    os.replace(NEW_NAME, NAMES / name)
    persist(NAMES)


def all_names():
    if not NAMES.is_dir():
        return {}
    names = sorted(path.name for path in NAMES.iterdir() if path != NEW_NAME)
    return {name: ids for name in names if (ids := read_name(name))}


def all_ids():
    if not IMAGES.is_dir():
        return set()
    return {path.stem for path in IMAGES.iterdir() if re.fullmatch(ID, path.stem)}


def find_image(name):
    """The image with this name or ID, which nobody deletes while we run."""
    if re.fullmatch(ID, name):
        image = Image(name)
        if not image.hold():
            die(f"there is no image with the ID {name} (to see all: fvm image ls)")
        return image
    check_name(name)
    ids, tried = read_name(name), []
    while ids != tried:  # the name may get another image before we hold this one
        image = Image(ids[0], label=name)
        if image.hold():
            return image
        ids, tried = read_name(name), ids
    die(f"there is no image named {name} (to see all: fvm image ls)")


def delete_unused():
    """Only the current image of a name keeps its snapshot, which is big and quickly made again."""
    names = all_names().values()
    current = {ids[0] for ids in names}
    named = {image_id for ids in names for image_id in ids}
    for image_id in all_ids() - current:
        image = Image(image_id)
        with image.unused() as is_unused:
            if is_unused:
                image.remove_snapshot()
            if is_unused and image_id not in named:
                for path in IMAGES.glob(f"{image_id}.*"):
                    path.unlink()


def give_name(name, image_id):
    """The caller has to hold the image."""
    with locked_directory(NAMES):
        ids = read_name(name)
        if ids[:1] != [image_id]:
            write_name(name, [image_id, *ids[:1]])
        delete_unused()


def swap_versions(name):
    with locked_directory(NAMES):
        ids = read_name(name)
        if len(ids) < 2:
            die(f"there is no previous image of {name}")
        write_name(name, [ids[1], ids[0]])
        delete_unused()


def remove_name(name):
    with locked_directory(NAMES):
        (NAMES / name).unlink(missing_ok=True)
        delete_unused()


def forget_previous():
    with locked_directory(NAMES):
        for name, ids in all_names().items():
            write_name(name, ids[:1])
        delete_unused()


# ---- New images


@contextlib.contextmanager
def new_image(name, disk, recipe):
    """Takes these files. Gives the image, which only gets the name if the block succeeds.

    If we have an image with this ID already, that one is used.
    """
    image = Image(ensure_id(recipe), label=name)
    with locked_directory(NAMES):
        if not image.disk.exists():
            os.replace(recipe, image.recipe)
            os.replace(disk, image.disk)
            persist(IMAGES)
        image.hold()
    try:
        yield image
    except BaseException:
        image.release()
        with locked_directory(NAMES):
            delete_unused()
        raise
    give_name(name, image.id)


def convert_named_files():
    """Earlier versions of fvm had the name of the image in the names of its files."""
    if not any(not re.fullmatch(ID, disk.stem) for disk in IMAGES.glob("*.ext4")):
        return
    with locked_directory(NAMES):
        for disk in IMAGES.glob("*.ext4"):
            if not re.fullmatch(ID, disk.stem):
                convert(disk.stem)
        for lock in IMAGES.glob("*.lock"):  # those of images that were deleted
            if not re.fullmatch(ID, lock.stem):
                lock.unlink()


def convert(name):
    """If we are interrupted, this can be repeated: the disk is moved last."""
    old = Image(name)
    with old.locked():
        image = Image(ensure_id(old.recipe))
        old.remove_snapshot()  # it contains the path of the disk
        image.recipe.write_text(old.recipe.read_text())
        if read_name(name)[:1] != [image.id]:
            write_name(name, [image.id, *read_name(name)[:1]])
        os.replace(old.disk, image.disk)
        old.recipe.unlink()
