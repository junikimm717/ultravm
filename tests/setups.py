# SPDX-License-Identifier: GPL-2.0-only
"""Checks of setups: settings with a name, in the file fvm.toml of a project."""

import concurrent.futures
import contextlib
import os
import subprocess
import tempfile
import tomllib

from harness import IMAGE, check, expect, succeeded


class Project:
    """A directory of its own, in which fvm runs."""

    def __init__(self, test, directory):
        self.test = test
        self.directory = directory
        self.file = f"{directory}/fvm.toml"

    def fvm(self, *arguments, below="."):
        command = [str(self.test.fvm_path), *map(str, arguments)]
        directory = os.path.join(self.directory, below)
        return subprocess.run(command, cwd=directory, capture_output=True, text=True, timeout=30)

    def write(self, text):
        with open(self.file, "w") as file:
            file.write(text)

    def read(self):
        with open(self.file) as file:
            return file.read()


@contextlib.contextmanager
def project(test, text=None):
    with tempfile.TemporaryDirectory(dir=test.scratch) as directory:
        new = Project(test, directory)
        if text is not None:
            new.write(text)
        yield new


@check("a new setup says what it blocked, and the command it names allows it")
def check_blocked_then_allowed(test):
    fetch = [
        "curl",
        "-s",
        "-m",
        "20",
        "-o",
        "/dev/null",
        "-w",
        "%{http_code}",
        "http://example.com",
    ]
    with project(test) as here:
        succeeded(here.fvm("new", "build", IMAGE))
        blocked = here.fvm("run", "build", "--", *fetch)
        expect(blocked.stdout, "000", "before")
        last = blocked.stderr.splitlines()[-1]
        expect(last, "To allow this: fvm allow build example.com")
        succeeded(here.fvm(*last.split("fvm ")[1].split()))
        done = succeeded(here.fvm("run", "build", "--", *fetch))
        expect((done.stdout, done.stderr), ("200", ""), "after")


@check("every setting of a setup has its effect, and options win")
def check_settings_have_their_effect(test):
    with project(test) as here:
        succeeded(here.fvm("new", "all", IMAGE))
        os.makedirs(f"{here.directory}/data/below")
        with open(f"{here.directory}/data/input", "w") as file:
            file.write("content")
        for setting in ["copy data", "directory /srv/x", "time 2s", "disk 5M", "env A=1 B=2"]:
            succeeded(here.fvm("set", "all", *setting.split(), below="data/below"))
        show = "pwd; cat input; echo; echo $A $B"
        done = succeeded(here.fvm("run", "all", "--", "sh", "-c", show, below="data"))
        expect(done.stdout.split("\n")[:3], ["/srv/x", "content", "1 2"])
        done = succeeded(here.fvm("run", "-e", "B=3", "-w", "/tmp", "all", "--", "sh", "-c", show))
        expect(done.stdout.split("\n")[:3], ["/tmp", "content", "1 3"], "with options")
        fill = ["dd", "if=/dev/zero", "of=/big", "bs=1M", "count=20", "conv=fsync"]
        expect(
            here.fvm("run", "all", "--", *fill).returncode != 0, True, "whether 5M are the limit"
        )
        succeeded(here.fvm("run", "-q", "100", "all", "--", *fill))
        done = here.fvm("run", "all", "--", "sleep", "9")
        expect((done.returncode, "fvm set all time" in done.stderr), (124, True), "time limit")


@check("changing a setup leaves the rest of the file alone")
def check_changes_leave_the_rest_alone(test):
    text = (
        "# mine\n[other] # keep\nimage = 'a\\b'\n\n[build]  # this one\nimage = \"x\" # why\n"
        'network = [ # some\n  "a.com", # first\n  "b.com"\n]\ntime = "5m"\n'
        '\n# last\n[end]\nimage="z"'
    )
    with project(test, text) as here:
        expect(tomllib.loads(text)["other"]["image"], "a\\b", "what Python reads")
        succeeded(here.fvm("set", "build", "time", "10m"))
        expect(here.read(), text.replace("5m", "10m"))
        succeeded(here.fvm("set", "build", "time", "none"))
        succeeded(here.fvm("set", "build", "env", 'A="\\'))
        succeeded(here.fvm("allow", "build", "c.com", "a.com"))
        succeeded(here.fvm("set", "end", "disk", "1G"))
        succeeded(here.fvm("new", "more", "y"))
        after = tomllib.loads(here.read())
        build = {"image": "x", "network": ["a.com", "b.com", "c.com"], "env": ['A="\\']}
        other = {"other": {"image": "a\\b"}, "end": {"image": "z", "disk": "1G"}}
        expect(after, {**other, "build": build, "more": {"image": "y"}})
        for comment in ("# mine\n[other] # keep\n", "# this one\n", "# why\n", "# last\n"):
            expect(comment in here.read(), True, f"whether {comment!r} is still there")


@check("servers allowed at the same time are all there")
def check_simultaneous_changes(test):
    with project(test) as here:
        succeeded(here.fvm("new", "build", IMAGE))
        servers = [f"s{i}.com" for i in range(20)]
        with concurrent.futures.ThreadPoolExecutor(10) as pool:
            for done in pool.map(lambda server: here.fvm("allow", "build", server), servers):
                succeeded(done)
        found = tomllib.loads(here.read())["build"]["network"]
        expect(sorted(found), sorted(servers))
        expect(os.listdir(here.directory), ["fvm.toml"], "files")


@check("mistakes in fvm.toml are refused, with the line and what helps")
def check_mistakes_are_refused(test):
    start = '[a]\nimage = "test"\n'
    mistakes = {
        'netwrok = ["a.com"]': "Did you mean network?",
        "time = 10": "a text in quotes",
        'time = "10"': "10m",
        'time = "ten"': "10m",
        'network = "a.com"': "needs a list",
        'network = ["https://a.com"]': "address of a page",
        'network = ["a.com" "b.com"]': "a comma",
        'network = ["a.com"': "a comma or ]",
        'image = "b"': "twice",
        "[a]": "twice",
        "[b": "no ]",
        'env = ["A"]': "NAME=VALUE",
        'time = "1m" x': "nothing may follow",
        'time = "1m': "closing",
        'directory = "x"': "starts with /",
        'copy = "/"': "a path from the one",
        'copy = "link"': "leads out of",
        'copy = ".."': "leads out of",
    }
    with project(test) as here:
        os.symlink("/etc", f"{here.directory}/link")
        for mistake, help_text in mistakes.items():
            here.write(start + mistake)
            done = here.fvm("run", "a", "--", "true")
            result = (done.returncode, help_text in done.stderr)
            expect((mistake, *result, done.stderr), (mistake, 125, True, done.stderr))
        here.write('image = "x"')
        expect("[build]" in here.fvm("show").stderr, True, "a value without a setup")
        here.write(start)
        succeeded(here.fvm("run", "a", "--", "true"))


@check("setups work for VMs that stay")
def check_setups_for_vms_that_stay(test):
    with project(test, f'[a]\nimage = "{IMAGE}"\nnetwork = ["example.com"]\n') as here:
        succeeded(here.fvm("start", "a", "from-setup"))
        try:
            look_up = ["exec", "from-setup", "--", "getent", "ahostsv4"]
            succeeded(here.fvm(*look_up, "example.com"))
            expect("iana.org" in here.fvm(*look_up, "iana.org").stderr, True, "whether it says so")
        finally:
            here.fvm("stop", "from-setup")
