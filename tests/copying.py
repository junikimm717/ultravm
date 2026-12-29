# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm run -o": getting files out of a VM that is thrown away."""

import subprocess
import time

from harness import IMAGE, CheckFailed, check, expect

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
