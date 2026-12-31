# SPDX-License-Identifier: GPL-2.0-only
"""Checks of tab completion: in the shells that are installed, and with names made by others."""

import os
import pty
import re
import select
import shutil
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor

from harness import IMAGE, ROOT, check, expect, succeeded

FILES = ROOT / "src/completion"
PROMPT = "READY>"
# What a shell has to be told so that it starts without the user's settings, but with ours
SHELLS = {
    "bash": (
        ["bash", "--norc", "--noprofile", "-i"],
        f"source {FILES}/fvm.bash; bind 'set bell-style none'; PS1='{PROMPT}'",
    ),
    "zsh": (
        ["zsh", "-f", "-i"],
        f"autoload -Uz compinit; compinit -D; source {FILES}/fvm.zsh; PS1='{PROMPT}'",
    ),
    "fish": (
        ["fish", "--no-config", "-i"],
        f"source {FILES}/fvm.fish; function fish_prompt; echo -n '{PROMPT}'; end",
    ),
}


def words(test, *typed):
    done = test.fvm("complete", *typed)
    return [line.split("\t")[0] for line in done.stdout.splitlines()]


class Terminal:
    """A shell that thinks somebody is typing."""

    def __init__(self, arguments, directory, environment):
        self.pid, self.fd = pty.fork()
        if not self.pid:
            os.chdir(directory)
            os.execvpe(arguments[0], arguments, environment)
        self.output = ""

    def wait_for(self, regex, seconds=10):
        deadline = time.monotonic() + seconds
        while not re.search(regex, self.output):
            left = deadline - time.monotonic()
            expect(left > 0, True, f"whether {regex} appears in {self.output!r}")
            if select.select([self.fd], [], [], max(left, 0))[0]:
                self.output += os.read(self.fd, 65536).decode(errors="replace")

    def type(self, text):
        self.output = ""
        os.write(self.fd, text.encode())

    def end(self):
        os.close(self.fd)
        os.waitpid(self.pid, 0)


def make_fake(fvm_path, directory):
    """An fvm that completes like the real one, but otherwise only notes its arguments."""
    directory.mkdir()
    (directory / "fvm").write_text(
        f'#!/bin/bash\n[ "$1" = complete ] && exec {fvm_path} "$@"\n'
        'printf "<%s>" "$@" >"$RESULT.new"; mv "$RESULT.new" "$RESULT"\n'
    )
    (directory / "fvm").chmod(0o755)


def result_of(shell, directory, fake, typed):
    """The arguments that fvm gets after typing this, Tab and Enter."""
    arguments, setup = SHELLS[shell]
    result = fake / f"{shell} {typed.replace('/', '_')}"
    environment = {**os.environ, "RESULT": str(result), "TERM": "xterm", "HOME": str(directory)}
    environment["PATH"] = f"{fake}:{environment['PATH']}"
    terminal = Terminal(arguments, directory, environment)
    try:
        terminal.type(setup + "\n")
        terminal.wait_for(f"(?s){PROMPT}'?.*{PROMPT}" if shell != "fish" else PROMPT)
        terminal.type(typed + "\t")
        time.sleep(0.3)  # there is no sign that a shell is done with completing
        terminal.type("\n")
        deadline = time.monotonic() + 5
        while not result.exists():
            expect(time.monotonic() < deadline, True, f"whether {shell} ran: {terminal.output!r}")
            time.sleep(0.01)
        return result.read_text()
    finally:
        terminal.end()


@check("tab completion in the shells that are installed")
def check_tab_completion_in_shells(test):
    here = test.scratch / "here"
    (here / "local dir").mkdir(parents=True)
    (here / "local dir/file").touch()
    cases = {
        "fvm chec": "<checkpoint>",
        "fvm exec tabb": "<exec><tabbed>",
        "fvm start --al": "<start><--allow>",
        "fvm cp tabb": "<cp><tabbed:>",
        "fvm cp tabbed:/usr/loc": "<cp><tabbed:/usr/local/>",
        "fvm cp tabbed:only-o": "<cp><tabbed:only-one>",
        "fvm cp loc": "<cp><local dir/>",
        "fvm cp ~/loc": f"<cp><{here}/local dir/>",
        "fvm run -i loc": "<run><-i><local dir/>",
    }
    fake = test.scratch / "bin"
    make_fake(test.fvm_path, fake)
    with test.started("tabbed") as execute, ThreadPoolExecutor(6) as pool:
        succeeded(execute("touch", "/root/only-one"))
        results = {
            (shell, typed): pool.submit(result_of, shell, here, fake, typed)
            for shell in filter(shutil.which, SHELLS)
            for typed in cases
        }
        for (shell, typed), result in results.items():
            expected = cases[typed]
            if shell == "zsh":  # removes a slash that it has added itself
                expected = expected.replace("dir/>", "dir>")
            expect(result.result(), expected, f"{shell}: {typed}")


@check("tab completion never offers a name that could be a command for the shell")
def check_tab_completion_is_harmless(test):
    evil = ["$(id)", "`id`", "a;id", "two words", "a\nb'", "-rf", "x\x1b[2J", "é", "~", "a&b"]
    with test.started("evil") as execute:
        succeeded(execute("sh", "-ec", 'mkdir /e; cd /e; touch -- "$@" fine', "sh", *evil))
        expect(words(test, "cp", "evil:/e/"), ["evil:/e/-rf", "evil:/e/a", "evil:/e/fine"])
        succeeded(execute("sh", "-c", "printf '#!/bin/sh\\nexec yes' >/bin/ls; chmod 755 /bin/ls"))
        begin = time.monotonic()
        words(test, "cp", "evil:/e/")
        expect(time.monotonic() - begin < 3, True, "whether it ends if the VM sends without end")
    (test.scratch / "fvm.toml").write_text('["$(id)"]\nimage = "x"\n[good]\nimage = "x"\n')
    done = subprocess.run(
        [test.fvm_path, "complete", "show", ""], cwd=test.scratch, capture_output=True, text=True
    )
    expect("id" in done.stdout, False, "whether a setup's name gets through")


@check("tab completion knows all commands and options, and stops where the VM's command begins")
def check_tab_completion_knows_everything(test):
    commands = words(test, "")
    listed = re.findall(r"^  fvm ([a-z]+)", test.fvm("--help").stdout, re.MULTILINE)
    expect(sorted(set(listed) - set(commands)), [], "commands that are missing")
    for command in set(commands) - {"image"}:
        in_help = re.findall(r"^  (--?\w+)", test.fvm(command, "--help").stdout, re.MULTILINE)
        expect(words(test, command, "-"), [*in_help, "--help"], f"options of {command}")
    expect(IMAGE in words(test, "run", "-t", "5", ""), True, "whether run offers the image")
    expect(IMAGE in words(test, "image", "rm", ""), True, "whether image rm offers it")
    expect(words(test, "run", IMAGE, "--", ""), [], "what is offered for the command")
