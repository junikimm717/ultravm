#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Breaks the rules in swarm/protocol.go, one at a time, and checks that the simulation notices."""

import argparse
import concurrent.futures
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
AT_ONCE = 4

# What is broken, the file, the text to replace, and with what
MUTANTS = [
    (
        "lease counts from the arrival of the request",
        "worker.go",
        "leaseEnd := request.Echo + w.lease",
        "leaseEnd := w.now() + w.lease",
    ),
    (
        "worker goes on after its lease",
        "worker.go",
        "if w.now() >= w.leaseEnd {\n\t\t\tfor",
        "if false {\n\t\t\tfor",
    ),
    (
        "worker starts jobs after its lease",
        "worker.go",
        "if !w.ready || w.now() >= w.leaseEnd ||",
        "if !w.ready ||",
    ),
    (
        "worker obeys requests that were overtaken",
        "worker.go",
        "request.Sequence > w.sequence",
        "true",
    ),
    (
        "worker obeys a coordinator that was replaced",
        "worker.go",
        "isNewer := request.Epoch == w.epoch &&",
        "isNewer :=",
    ),
    (
        "worker obeys requests to the one before the crash",
        "worker.go",
        "if request.Boot != w.boot {",
        "if false {",
    ),
    (
        "coordinator does not wait for the lease to end",
        "cluster.go",
        "now.After(m.lastEcho.Add(c.lease+c.reserve()))",
        "now.After(m.lastEcho.Add(c.lease/2))",
    ),
    (
        "coordinator forgets that a request may have arrived",
        "cluster.go",
        "m.lastEcho = echoTime\n",
        "m.lastEcho = echoTime.Add(-c.lease)\n",
    ),
    (
        "coordinator notes the lease too late",
        "cluster.go",
        "m.lastEcho = echoTime\n",
        "go func() { c.mutex.Lock(); m.lastEcho = echoTime; c.mutex.Unlock() }()\n",
    ),
    (
        "coordinator accepts results from who has lost the job",
        "cluster.go",
        "if !m.hasLocked(a) {",
        "if c.jobs[a.Job].isOver {",
    ),
    (
        "new coordinator forgets what was running",
        "cluster.go",
        'if e.State != running || e.Machine == "" {',
        "if true {",
    ),
    (
        "coordinator does not record what it starts",
        "cluster.go",
        "if err := c.record.addDurably(started); err != nil {",
        "if err := c.record.addDurably(nil); err != nil {",
    ),
    (
        "damaged results are accepted",
        "machine.go",
        "err != nil || sum != status.SHA256",
        "err != nil || false && sum != status.SHA256",
    ),
    (
        "jobs of a worker that was started again are forgotten",
        "machine.go",
        's.releaseLocked(m, fromOtherBoots, "the worker was started again")',
        "for _, a := range fromOtherBoots { delete(m.assigned, a) }",
    ),
    (
        "jobs that run since the crash of a worker are given out as well",
        "machine.go",
        "return m.assigned[a] == reply.Boot",
        "return m.boot == reply.Boot",
    ),
    (
        "a worker says that it has ended when its VMs have",
        "worker.go",
        "	w.waitUntilIdle() // our",
        "	// our",
    ),
]


def simulate(directory, seeds):
    command = [
        "go",
        "test",
        "-count=1",
        "-run",
        "SimulatedDisasters|Rule",
        ".",
        "-seeds",
        str(seeds),
    ]
    done = subprocess.run(command, cwd=directory, capture_output=True, text=True, timeout=300)
    if done.returncode == 0:
        return None
    noticed = re.findall(r"seed \d+.*|rule broken.*", done.stdout)
    # Anything else, such as a program that does not compile, proves nothing
    return noticed[0] if noticed else "FAILED: " + (done.stdout + done.stderr)[:300]


def try_mutant(mutant, seeds):
    name, file, original, replacement = mutant
    with tempfile.TemporaryDirectory() as scratch:
        directory = pathlib.Path(scratch) / "swarm"
        shutil.copytree(ROOT / "swarm", directory)
        if original:
            text = (directory / file).read_text()
            if text.count(original) != 1:
                return name, f"the text to replace is not exactly once in {file}", False
            (directory / file).write_text(text.replace(original, replacement))
        noticed = simulate(directory, seeds)
    is_good = bool(noticed) and "FAILED" not in noticed if original else not noticed
    return name, noticed or "nothing found", is_good


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--only", default="", metavar="TEXT", help="those with this in their name")
    parser.add_argument("--seeds", type=int, default=400, help="simulations for each")
    options = parser.parse_args()
    mutants = [m for m in MUTANTS if options.only in m[0]] + [("no planted bug", "", "", "")]
    with concurrent.futures.ThreadPoolExecutor(AT_ONCE) as pool:
        results = list(pool.map(lambda mutant: try_mutant(mutant, options.seeds), mutants))
    for name, noticed, is_good in results:
        print(f"{'ok   ' if is_good else 'WRONG'} {name:56} {noticed[:110]!r}")
    sys.exit(0 if all(is_good for _, _, is_good in results) else 1)


if __name__ == "__main__":
    main()
