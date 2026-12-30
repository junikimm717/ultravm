# SPDX-License-Identifier: GPL-2.0-only
"""Checks of building images in a project: what they can use, and that nothing is left behind."""

import json
import os
import signal
import subprocess

from harness import (
    ROOT,
    CheckFailed,
    check,
    console,
    expect,
    succeeded,
    wait_until_no_children,
)

# Small, and quite different from Debian. Not from Docker's own server, which allows only few
# downloads per hour.
BASE = "mirror.gcr.io/library/alpine:3.22"


def project(test, name):
    """A directory after "fvm init", and a function that runs fvm in it."""
    directory = test.scratch / name
    directory.mkdir()

    def fvm(*arguments, **more):
        environment = {key: value for key, value in os.environ.items() if key != "FVM_HOME"}
        # If something ignores the project, it must not end up with the user.
        environment["XDG_DATA_HOME"] = str(test.scratch / "not-here")
        options = {"cwd": directory, "env": environment, "text": True, **more}
        return subprocess.run([test.fvm_path, *arguments], capture_output=True, **options)

    succeeded(fvm("init"))
    return directory, fvm


def write_recipe(directory, setup=None, base=BASE, typical="true"):
    directory.mkdir()
    text = f"base = {base}\nsize = 1G\nmemory = 256\ncpus = 1\ntypical = {typical}\n"
    (directory / "recipe").write_text(text)
    if setup:
        (directory / "setup.sh").write_text(setup)


def unfinished(directory):
    return [path.name for path in (directory / ".fvm/work").iterdir()]


@check("an image from a tag, with files next to setup.sh, inside a project")
def check_an_image_from_a_tag(test):
    directory, fvm = project(test, "project")
    write_recipe(
        directory / "vm",
        "cp list.txt /root/copied\nid -u >> /root/copied\nprintf 'no end of line'",
        typical="grep project /root/copied",
    )
    (directory / "vm/list.txt").write_text("from the project\n")
    built = succeeded(fvm("image", "build", "tools", "vm"))
    expect("typical command" in built.stderr, False, "whether the typical command has failed")
    below = directory / "vm"
    expect(fvm("run", "tools", "--", "cat", "copied", cwd=below).returncode, 1, "without -w")
    done = succeeded(fvm("run", "-w", "/root", "tools", "--", "cat", "copied", cwd=below))
    expect(done.stdout, "from the project\n0\n")
    expect(succeeded(fvm("run", "tools", "--", "ls", "/fastvm")).stdout, "agent\ninit\n")
    (recipe,) = (directory / ".fvm/images").glob("*.recipe")
    pinned = recipe.read_text().splitlines()[0]
    expect(pinned in built.stderr, True, f"whether {pinned!r} was recommended")

    # The copy of a project in a VM needs neither its images nor our secret.
    listed = succeeded(fvm("run", "-i", ".", "tools", "--", "ls", "-A"))
    expect(listed.stdout, "vm\n", "files in the VM")
    succeeded(fvm("image", "clean"))
    expect(list((directory / ".fvm/cache").iterdir()), [], "downloads after fvm image clean")
    succeeded(fvm("run", "tools", "--", "true"))
    expect((test.scratch / "not-here").exists(), False, "whether there are files elsewhere")


@check("an image without setup.sh, and names that do not exist")
def check_an_image_without_setup(test):
    directory, fvm = project(test, "plain")
    write_recipe(directory / "vm", typical="exit 7")
    built = succeeded(fvm("image", "build", "plain", "vm"))
    expect("failed with exit status 7: exit 7" in built.stderr, True, "whether we are told")
    release = succeeded(fvm("run", "plain", "--", "cat", "/etc/alpine-release")).stdout
    expect(release.startswith("3.22."), True, f"version {release!r}")
    for number, base in enumerate(("alpine:no-such-tag", "no/such-image-of-fvm", "Not A Name")):
        write_recipe(directory / f"wrong{number}", base=base)
        done = fvm("image", "build", "wrong", f"wrong{number}")
        expect((done.returncode, "Traceback" in done.stderr), (1, False), base)


@check("a build that is stopped leaves neither a VM nor files behind")
def check_a_build_that_is_stopped(test):
    directory, fvm = project(test, "stopped")
    write_recipe(directory / "vm", "echo in setup\nsleep 60\n")
    for number in (signal.SIGINT, signal.SIGTERM, signal.SIGKILL):
        builder = subprocess.Popen(
            [test.fvm_path, "image", "build", "never", "vm"],
            cwd=directory,
            env={**os.environ, "FVM_HOME": str(directory / ".fvm")},
            stderr=subprocess.PIPE,
            text=True,
        )
        for line in builder.stderr:
            if "in setup" in line:
                break
        expect(len(unfinished(directory)), 1, "unfinished builds while it runs")
        builder.send_signal(number)
        messages = builder.stderr.read()
        builder.wait(timeout=5)
        expect("Traceback" in messages, False, "whether it crashed")
        if left := wait_until_no_children(3):
            raise CheckFailed(f"after {number.name}: {left} still run")
        if number != signal.SIGKILL:
            expect(unfinished(directory), [], f"unfinished builds after {number.name}")
    expect(len(unfinished(directory)), 1, "unfinished builds after SIGKILL")
    succeeded(fvm("image", "clean"))
    expect(unfinished(directory), [], "unfinished builds after the next command")


@check("a .fvm that others have made is refused")
def check_a_fvm_directory_of_others_is_refused(test):
    directory, fvm = project(test, "cloned")
    expect(fvm("run", "nosuch", "--", "true").stderr.count("cloned/.fvm"), 1, "uses its .fvm")
    (directory / ".fvm/images").mkdir()
    (directory / ".fvm/made-by-fvm-init").write_text("0" * 32)
    for arguments in (["run", "x", "--", "true"], ["image", "ls"]):
        done = fvm(*arguments)
        expect((done.returncode, "fvm init" in done.stderr), (125, True), str(arguments))
    expect(fvm("init").returncode, 125, "status of fvm init there")
    (directory / ".fvm/images").rmdir()  # the .fvm of another program
    expect(fvm("image", "ls").returncode, 0)


@check("the example with an image of its own works")
def check_the_example_works(test):
    output = test.scratch / "warm"
    script = ROOT / "examples/warm-python/make-snapshot.sh"
    libraries = {**os.environ, "FVM_LIB": str(test.programs)}
    made = subprocess.run(
        [script, test.disk, output], env=libraries, capture_output=True, text=True, timeout=120
    )
    succeeded(made)
    lines = [
        console([test.programs / "fastvm", "-r", f"{output}.snap"], timeout=20) for _ in range(2)
    ]
    first, second = (json.loads(next(x for x in run if x.startswith("{"))) for run in lines)
    expect(first["random_before_seeding"], second["random_before_seeding"], "the same state")
    expect(first["urandom"] == second["urandom"], False, "whether random numbers repeat")


@check("many can work on images at the same time")
def check_many_can_work_on_images(test):
    # Each looks for unfinished files that others have left behind, while those delete their own.
    script = (
        "import image_common\nfor _ in range(200):\n    with image_common.work_directory(): pass"
    )
    environment = {
        **os.environ,
        "FVM_HOME": str(test.scratch / "crowded"),
        "PYTHONPATH": str(test.programs),
        "PYTHONDONTWRITEBYTECODE": "1",
    }
    workers = [
        subprocess.Popen(["python3", "-c", script], env=environment, stderr=subprocess.PIPE)
        for _ in range(8)
    ]
    expect({worker.communicate(timeout=30)[1] for worker in workers}, {b""}, "errors")
