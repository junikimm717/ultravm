#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Measures how many AI agents can work on one computer, each in a VM of its own.

The agents are pretended: each goes through the same steps of a programming task
(bench/agent_steps.py), and waits between them, as if a model were thinking. Reports how much slower
the steps are than those of a single agent, and how much memory everything needs.

To not disturb the rest of the computer, run it in a limited part of it, such as 8 GB and 8 CPUs:

    systemd-run --user --scope -p MemoryMax=8G -p MemorySwapMax=0 -p OOMPolicy=continue
        taskset -c 0-7 bench/agents.py 1 8  (as one line)

If memory runs out, Linux ends some of the VMs, and their agents count as failed.
"""

import argparse
import json
import os
import pathlib
import random
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
TASK = ("explore install build test explore edit test lint edit test commit explore").split()
THINKING = (2.0, 8.0)  # seconds, from and to
STEP_LIMIT = "120"


class Agent(threading.Thread):
    def __init__(self, bench, number, count):
        super().__init__()
        self.bench, self.name_of_vm = bench, f"agent{number}"
        self.random = random.Random(number)  # the same pauses in every run
        self.steps, self.failure = [], None
        # Not all at the same step, as they would all compile at the same moment
        first = number * len(TASK) // count
        self.task = TASK[first:] + TASK[:first]

    def fvm(self, *arguments):
        # If memory runs out, a VM has to go, and not this program
        command = ["choom", "-n", "500", "--", self.bench.fvm, *arguments]
        done = subprocess.run(command, capture_output=True, text=True)
        if done.returncode:
            raise RuntimeError(f"fvm {arguments[0]}: {done.stderr.strip()[-200:]}")
        return done.stdout

    def step(self, name):
        command = ["python3", "/work/agent_steps.py", name]
        start = time.monotonic()
        report = self.fvm("exec", "-t", STEP_LIMIT, self.name_of_vm, "--", *command)
        end = time.monotonic()
        return {"step": name, "start": start, "seconds": end - start, **json.loads(report)}

    def prepare(self):
        self.fvm("start", self.bench.image, self.name_of_vm)
        self.fvm("cp", f"{self.bench.files}/.", f"{self.name_of_vm}:/work")
        self.fresh = self.step("nothing")
        self.step("prepare")

    def run(self):
        try:
            for name in self.task:
                time.sleep(self.random.uniform(*THINKING))
                self.steps.append(self.step(name))
        except RuntimeError as error:
            self.failure = str(error)


class Cgroup:
    """What the kernel counts for all programs that were started in the same scope as this one."""

    def __init__(self):
        path = pathlib.Path("/proc/self/cgroup").read_text().split("::")[1].strip()
        self.directory = pathlib.Path("/sys/fs/cgroup" + path)

    def numbers(self, file):
        lines = (self.directory / file).read_text().splitlines()
        return {line.split()[0]: int(line.split()[1]) for line in lines}

    def memory(self):
        """MiB that cannot be dropped, unlike cached files."""
        return self.numbers("memory.stat")["anon"] >> 20

    def cpu_seconds(self):
        return self.numbers("cpu.stat")["usage_usec"] / 1e6

    def stalled_seconds(self):
        text = (self.directory / "memory.pressure").read_text().splitlines()[0]
        return int(text.split("total=")[1]) / 1e6


def measure(bench, count):
    group = Cgroup()
    agents = [Agent(bench, number, count) for number in range(count)]
    try:
        for agent in agents:
            agent.prepare()
        cpu, stalled, start = group.cpu_seconds(), group.stalled_seconds(), time.monotonic()
        samples = []
        for agent in agents:
            agent.start()
        while any(agent.is_alive() for agent in agents):
            samples.append(group.memory())
            time.sleep(0.1)
        seconds = time.monotonic() - start
        return {
            "agents": count,
            "seconds": seconds,
            "cpu_seconds": group.cpu_seconds() - cpu,
            "stalled_seconds": group.stalled_seconds() - stalled,
            "memory": samples,
            "fresh": agents[0].fresh,
            "steps": [agent.steps for agent in agents],
            "failures": [agent.failure for agent in agents if agent.failure],
        }
    finally:
        for agent in agents:
            subprocess.run([bench.fvm, "stop", agent.name_of_vm], capture_output=True)


def medians(result):
    seconds = {}
    for steps in result["steps"]:
        for step in steps:
            seconds.setdefault(step["step"], []).append(step["seconds"])
    return {name: statistics.median(values) for name, values in seconds.items()}


def report(result, alone):
    now = medians(result)
    slower = [now[name] / alone[name] for name in now if name in alone]
    done = sum(len(steps) == len(TASK) for steps in result["steps"])
    print(
        f"{result['agents']:4} agents: {done} finished, "
        f"steps take {statistics.mean(slower) if slower else 0:5.2f} times as long, "
        f"memory {max(result['memory'])} MB at most, "
        f"{100 * result['cpu_seconds'] / result['seconds'] / len(os.sched_getaffinity(0)):.0f}% "
        f"of the CPUs, {result['stalled_seconds']:.1f} s stalled for memory",
        flush=True,
    )
    if result["agents"] > 1 and slower:
        print(
            "    ",
            ", ".join(f"{name} {now[name] / alone[name]:.1f}" for name in alone if name in now),
        )
    for failure in result["failures"][:3]:
        print(f"     failed: {failure}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("counts", nargs="+", type=int, help="numbers of agents, such as 1 4 8")
    parser.add_argument("--fvm", default=str(ROOT / "build/fvm"), help="default: build/fvm")
    parser.add_argument("--image", default="dev", help="needs python3, node, g++ and git")
    parser.add_argument("--save", metavar="FILE", help="write all that was measured, as JSON")
    options = parser.parse_args()
    results, alone = [], {}
    with tempfile.TemporaryDirectory(prefix="fvm-agents-") as files:
        shutil.copy(ROOT / "bench/agent_steps.py", files)
        options.files = files
        for count in options.counts:
            result = measure(options, count)
            alone = alone or medians(result)
            report(result, alone)
            results.append(result)
            if options.save:
                pathlib.Path(options.save).write_text(json.dumps(results))
    sys.exit(any(result["failures"] for result in results))


if __name__ == "__main__":
    main()
