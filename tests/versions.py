# SPDX-License-Identifier: GPL-2.0-only
"""Checks of what image names mean, and which images are deleted when."""

import concurrent.futures
import contextlib
import os
import pathlib
import subprocess
import tempfile
import time

from harness import IMAGE, check, expect, succeeded


@contextlib.contextmanager
def home_with(test, *names):
    """Images in a directory of their own: small copies, which differ only in what they say."""
    # Not always the same one: on a computer with few CPUs, these tests share a scratch directory
    home = pathlib.Path(tempfile.mkdtemp(prefix="home", dir=test.scratch))
    (home / "images").mkdir()
    environment = {"FVM_HOME": str(home)}

    def fvm(*arguments, **more):
        return test.fvm(*arguments, environment=environment, **more)

    # As earlier versions of fvm have stored them
    for name in names:
        disk = home / f"images/{name}.ext4"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always", test.disk, disk], check=True)
        disk.chmod(0o600)
        recipe = test.image_file("recipe").read_text()
        (home / f"images/{name}.recipe").write_text(recipe.split("\nid =")[0] + "\n")
        (home / f"images/{name}.lock").touch()
    yield home, fvm


def id_of(fvm, name):
    return succeeded(fvm("image", "id", name)).stdout


def files(home):
    return sorted(path.name for path in (home / "images").iterdir() if path.suffix != ".lock")


def all_files(*ids):
    return sorted(f"{i}.{end}" for i in ids for end in ("ext4", "key", "recipe", "snap"))


def without_snapshot(image_id):
    return [f"{image_id}.ext4", f"{image_id}.recipe"]


@check("images of earlier versions of fvm get an ID, and their names stay")
def check_conversion(test):
    with home_with(test, "one", "two") as (home, fvm):
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            done = list(pool.map(lambda _: fvm("run", "one", "--", "echo", "ok"), range(8)))
        expect([succeeded(one).stdout for one in done], ["ok"] * 8)
        one, two = id_of(fvm, "one"), id_of(fvm, "two")
        expect(files(home), sorted(all_files(one) + without_snapshot(two)))
        expect(fvm("run", "nosuch", "--", "true").returncode, 125, "status of an unknown name")
        expect(succeeded(fvm("run", one, "--", "echo", "by ID")).stdout, "by ID")
        for wrong in ("0123456789ab", ".new", "a/b", "../x"):
            expect(fvm("image", "name", "one", wrong).returncode, 1, f"status for {wrong!r}")


@check("a name remembers its previous image, and older ones are deleted")
def check_previous_images(test):
    with home_with(test, "a", "b", "c") as (home, fvm):
        a, b, c = (id_of(fvm, name) for name in "abc")
        succeeded(fvm("image", "name", "a", "x"))
        succeeded(fvm("image", "name", "b", "x"))
        succeeded(fvm("image", "name", "b", "x"))  # changes nothing
        expect(id_of(fvm, "x"), b)
        succeeded(fvm("image", "undo", "x"))
        expect(id_of(fvm, "x"), a)
        succeeded(fvm("image", "undo", "x"))
        succeeded(fvm("image", "name", "c", "x"))  # a is not the previous one of x any more
        succeeded(fvm("image", "rm", "a"))
        # undo has made the snapshot of b, which is still the current image of the name b
        expect(files(home), sorted(all_files(b) + without_snapshot(c)))
        listed = succeeded(fvm("image", "ls")).stdout.splitlines()
        expect([line.split("\t")[:2] for line in listed], [["b", b], ["c", c], ["x", c]])
        expect(f"previous: {b}" in listed[2], True, f"the previous one in {listed[2]!r}")
        succeeded(fvm("image", "rm", "b"))
        expect(files(home), sorted(without_snapshot(b) + without_snapshot(c)))
        succeeded(fvm("image", "clean", "--previous"))
        expect(files(home), without_snapshot(c))
        expect(fvm("image", "undo", "x").returncode, 1, "status without a previous image")
        succeeded(fvm("image", "rm", "x"))
        succeeded(fvm("image", "rm", "c"))
        expect(files(home), [])


@check("an image that a VM or a swarm uses is not deleted before that ends")
def check_images_in_use(test):
    with home_with(test, "a", "b") as (home, fvm):
        a, b = id_of(fvm, "a"), id_of(fvm, "b")
        holder = subprocess.Popen(
            [test.fvm_path, "image", "hold", "b"],
            env={**os.environ, "FVM_HOME": str(home)},
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        expect(holder.stdout.readline(), f"{b}\n")
        succeeded(fvm("start", "a", "user"))
        try:
            for name in "ab":
                succeeded(fvm("image", "rm", name))
            expect(files(home), sorted(all_files(a) + without_snapshot(b)), "while in use")
            succeeded(fvm("save", "user", "saved"))  # needs to know about the image
            saved = id_of(fvm, "saved")
        finally:
            fvm("stop", "user")
            holder.communicate()
        deadline = time.monotonic() + 5  # Linux needs a moment to remove a killed VM
        while f"{a}.ext4" in files(home) and time.monotonic() < deadline:
            succeeded(fvm("image", "clean"))
        expect(files(home), all_files(saved), "after that")


@check("exporting and importing keeps the ID, and an image that is there is used")
def check_exporting_keeps_the_id(test):
    with home_with(test) as (home, fvm):
        original = id_of(test.fvm, IMAGE)
        file = test.scratch / "exported"
        succeeded(test.fvm("image", "export", IMAGE, file))
        for name in ("one", "two"):
            succeeded(fvm("image", "import", name, file))
            expect(id_of(fvm, name), original)
        expect(files(home), all_files(original))
