#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""What an AI agent that works on a project does, one step at a time. Runs inside a VM.

agent_steps.py STEP prints a line of JSON: how much memory the step used at most, and what was left
in use when it had ended. bench/agents.py copies this file into the VMs and calls it.
"""

import json
import os
import subprocess
import sys
import tarfile
import threading
import time
from pathlib import Path

PROJECT = Path("/work/project")
PACKAGES = Path("/work/packages.tar")
SAMPLE_PAUSE = 0.02  # seconds

CPP = """#include <iostream>
#include <map>
#include <regex>
#include <string>
int part%d(const std::string &text) {
    std::map<std::string, int> count;
    std::regex word("[a-z]+");
    for (std::sregex_iterator i(text.begin(), text.end(), word), end; i != end; ++i)
        count[i->str()]++;
    return count.size() + %d;
}
"""

# About as much as a big test suite needs, for about a second
TEST = """
import json, random
random.seed(1)
data = [{"id": i, "name": "item%d" % i, "tags": [random.random()] * 3} for i in range(700000)]
assert len(json.loads(json.dumps(data[:100000]))) == 100000
"""

LINT = """
const fs = require('fs'); let lines = 0;
const read = f => fs.readFileSync('js/' + f, 'utf8');
for (const f of fs.readdirSync('js')) lines += read(f).split('\\n').length;
console.log(lines);
"""


def prepare():
    (PROJECT / "js").mkdir(parents=True)
    for i in range(1500):
        text = "".join(f"export const v{i}_{n} = {n}; // TODO\n" for n in range(20 + i % 100))
        (PROJECT / f"js/file{i}.js").write_text(text)
    for i in range(4):
        (PROJECT / f"part{i}.cc").write_text(CPP % (i, i))
    (PROJECT / "test.py").write_text(TEST)
    (PROJECT / "lint.js").write_text(LINT)
    (PROJECT / ".gitignore").write_text("node_modules\n*.o\n")
    with tarfile.open(PACKAGES, "w") as archive:
        for i in range(4000):
            source = PROJECT / f"js/file{i % 1500}.js"
            archive.add(source, f"node_modules/package{i // 40}/{i}.js")
    shell("git init -q && git add . && git commit -qm start")


STEPS = {
    "explore": "git status --short && ls -R js | wc -l && grep -r v7_ js | wc -l",
    "install": "rm -rf node_modules && tar -xf ../packages.tar",
    "build": "for i in 0 1 2 3; do g++ -O2 -c part$i.cc & done; wait",
    "edit": "echo '// edited' >> part1.cc && g++ -O2 -c part1.cc",
    "test": "python3 test.py",
    "lint": "node lint.js",
    "commit": "git add . && git commit -qm change --allow-empty",
}


def shell(command):
    who = {f"GIT_{role}_{what}": "agent@example.com" for role in ("AUTHOR", "COMMITTER")
           for what in ("NAME", "EMAIL")}  # fmt: skip
    subprocess.run(command, shell=True, cwd=PROJECT, check=True, stdout=subprocess.DEVNULL,
                   env={**os.environ, **who})  # fmt: skip


def memory():
    """In MiB: all that is not free, and the part of it that holds files."""
    with open("/proc/meminfo") as file:
        value = {line.split(":")[0]: int(line.split()[1]) >> 10 for line in file}
    return value["MemTotal"] - value["MemFree"], value["Cached"] + value["Buffers"]


def run_step(command):
    peak = memory()[0]
    ended = threading.Event()

    def watch():
        nonlocal peak
        while not ended.wait(SAMPLE_PAUSE):
            peak = max(peak, memory()[0])

    watcher = threading.Thread(target=watch)
    watcher.start()
    try:
        shell(command)
    finally:
        ended.set()
        watcher.join()
    used, files = memory()
    return {"peak": max(peak, used), "after": used, "files": files}


def main():
    step = sys.argv[1]
    result = {"peak": 0}
    if step == "prepare":
        prepare()
    elif step != "nothing":
        result = run_step(STEPS[step])
    result.setdefault("after", memory()[0])
    result.setdefault("files", memory()[1])
    print(json.dumps(result))
    time.sleep(0)


if __name__ == "__main__":
    main()
