# SPDX-License-Identifier: GPL-2.0-only
"""Checks of getting files into and out of a VM: "fvm run -o", and "fvm cp"."""

import os
import subprocess
import time

from harness import IMAGE, CheckFailed, check, expect, succeeded

WRITE = "mkdir /out; echo result > /out/file; "


@check("-o copies files out, also after a failure or when the time is up")
def check_copying_out(test):
    for name, script, status in (
        ("success", "true", 0),
        ("failure", "exit 3", 3),
        ("late", "sleep 60", 124),
        ("late-and-loud", "yes", 124),
    ):
        target = test.scratch / name
        options = ["-t", 1, "-o", f"/out={target}"]
        done = test.run("sh", "-c", WRITE + script, options=options)
        expect(done.returncode, status, f"status of {name}")
        expect((target / "file").read_text(), "result\n", f"file of {name}")


@check("-o reports what it could not copy, and never writes into an existing directory")
def check_failures_of_copying_out(test):
    target = test.scratch / "target"
    done = test.run("true", options=["-o", f"/missing={target}"])
    expect((done.returncode, "could not copy" in done.stderr), (125, True), "a missing directory")
    done = test.run("sh", "-c", WRITE, options=["-o", f"/out={target}"])
    expect(done.returncode, 125, "status with an existing directory")
    expect(list(target.iterdir()), [], "what is in there")


@check("output that comes too late is cut off, and has no hole in the middle")
def check_late_output_has_no_hole(test):
    command = [test.fvm_path, "run", "-t", "1", IMAGE, "--", "seq", "100000000"]
    with subprocess.Popen(command, stdout=subprocess.PIPE) as client:
        time.sleep(1.6)  # until after the limit, but before fvm gives up
        lines = client.stdout.read().split(b"\n")[:-1]
    expect(client.returncode, 124)
    if not lines or lines != [b"%d" % number for number in range(1, len(lines) + 1)]:
        raise CheckFailed(f"not the first {len(lines)} lines")


@check("cp copies a directory unchanged")
def check_cp_copies_a_directory_unchanged(test):
    source, result = test.scratch / "source", test.scratch / "result"
    source.mkdir()
    (source / "file").write_bytes(os.urandom(5 << 20))
    (source / "link").symlink_to("file")
    with test.started("copier"):
        succeeded(test.fvm("cp", source, "copier:/work/copy"))
        succeeded(test.fvm("cp", "copier:/work/copy", result))
        again = test.fvm("cp", "copier:/work/copy/.", result)
    expect(sorted(path.name for path in result.iterdir()), ["file", "link"], "files")
    expect(os.readlink(result / "link"), "file", "link")
    if (source / "file").read_bytes() != (result / "file").read_bytes():
        raise CheckFailed("the file's contents differ")
    expect(again.returncode, 125, "status of a copy into an existing directory")


@check("cp puts files where cp -r would")
def check_cp_puts_files_where_cp_would(test):
    project, here = test.scratch / "project", test.scratch / "here"
    project.mkdir()
    here.mkdir()
    (project / "tool").write_text("new")
    (project / "tool").chmod(0o755)
    (here / "tool").write_text("old")
    with test.started("placer") as execute:
        for source, target in [
            (project, "placer:/new"),  # does not exist yet
            (project, "placer:/new"),  # exists
            (f"{project}/.", "placer:/contents"),
            (project / "tool", "placer:/made/by/cp/"),
            (project / "tool", "placer:named"),
        ]:
            succeeded(test.fvm("cp", source, target))
        places = [
            "/new/tool",
            "/new/project/tool",
            "/contents/tool",
            "/made/by/cp/tool",
            "/root/named",
        ]
        succeeded(execute("sh", "-ec", 'for f; do test -x "$f"; done', "sh", *places))

        succeeded(test.fvm("cp", "placer:/new/tool", here))
        succeeded(test.fvm("cp", "placer:/new/project", here))
        (here / "link").symlink_to(here / "tool")
        refused = [
            ("placer:/new/project", here),  # here/project exists by now
            ("placer:/new/tool", here / "link"),
            ("placer:/new/missing", here),
            ("placer:/new/tool", "placer:/new/other"),
            (project, here / "both-here"),
        ]
        statuses = [test.fvm("cp", source, target).returncode for source, target in refused]
    expect(statuses, [125] * len(refused), "statuses of what is refused")
    expect((here / "tool").read_text(), "new", "a file that was replaced")
    expect(os.access(here / "tool", os.X_OK), True, "whether it is executable")
    expect(sorted(path.name for path in here.iterdir()), ["link", "project", "tool"], "files")
