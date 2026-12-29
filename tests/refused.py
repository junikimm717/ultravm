# SPDX-License-Identifier: GPL-2.0-only
"""Checks what happens if KVM refuses to run a VM. refused.c makes it do that."""

import os
import subprocess

from harness import CheckFailed, check, expect, guest_program


@check("a VM goes on if the processor refuses for a moment to run it")
def check_a_vm_goes_on_after_refused_entries(test):
    command = test.boot_command("features.sh")
    command[0] = guest_program("fastvm-refused")
    done = refused_run(command, refusals=20)
    expect(done.returncode, 0, "status with short phases")
    if done.stdout.count("refused\n") < 3:
        raise CheckFailed(f"nothing was refused: {done.stdout[-300:]!r}")
    done = refused_run(command, refusals=10**9)
    if done.returncode == 0 or "KVM cannot enter vCPU" not in done.stderr:
        raise CheckFailed(f"no message if it never works again: {done.stderr[-300:]!r}")


def refused_run(command, refusals):
    environment = {**os.environ, "REFUSALS": str(refusals)}
    return subprocess.run(command, env=environment, capture_output=True, text=True, timeout=30)
