# SPDX-License-Identifier: GPL-2.0-only
"""Checks of fvm at a terminal: this program plays the user."""

import fcntl
import os
import pty
import select
import struct
import subprocess
import termios
import time

from harness import IMAGE, CheckFailed, check, expect


class User:
    """Someone at a terminal in which fvm runs a command in a new VM."""

    def __init__(self, test, *arguments, rows=30, columns=100):
        self.screen, self.terminal = pty.openpty()
        self.resize(rows, columns)
        self.settings = termios.tcgetattr(self.terminal)
        self.fvm = subprocess.Popen(
            [test.fvm_path, *arguments],
            stdin=self.terminal,
            stdout=self.terminal,
            stderr=self.terminal,
            env={**os.environ, "TERM": "xterm-256color"},
            preexec_fn=self.log_in,
        )
        self.seen = b""

    def log_in(self):
        os.setsid()
        fcntl.ioctl(self.terminal, termios.TIOCSCTTY, 0)

    def resize(self, rows, columns):
        fcntl.ioctl(self.terminal, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))

    def type(self, text):
        os.write(self.screen, text.encode())

    def wait_for(self, text, seconds=10):
        """Returns what came before the text, and forgets it."""
        deadline = time.monotonic() + seconds
        while text.encode() not in self.seen:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.screen], [], [], left)[0]:
                raise CheckFailed(f"no {text!r} on the screen, but {self.seen[-300:]!r}")
            self.seen += os.read(self.screen, 65536)
        before, self.seen = self.seen.split(text.encode(), 1)
        return before.decode(errors="replace")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.fvm.kill()
        self.fvm.wait()
        os.close(self.screen)
        os.close(self.terminal)


def user_of_command(test, *command):
    user = User(test, "run", "-T", "-t", "30", IMAGE, "--", *command)
    user.wait_for(" ms")  # how long the VM took to start
    return user


@check("-T: size, resizing, Ctrl-C and exit status")
def check_terminal_basics(test):
    with user_of_command(test, "bash", "--norc") as user:
        user.type("tty; stty size; echo $TERM; echo fir''st\n")
        shown = user.wait_for("first")
        for wanted in ("/dev/pts/", "30 100", "xterm-256color"):
            expect(wanted in shown, True, f"{wanted!r} in {shown!r}")
        # A program in the terminal has to be told, too
        user.type("""sh -c 'trap "stty size; echo resi""zed; exit" WINCH; echo rea""dy; """)
        user.type("""while :; do sleep .1; done'\n""")
        user.wait_for("ready")
        user.resize(41, 123)
        expect("41 123" in user.wait_for("resized"), True, "the new size is shown")
        user.type("sleep 60 || echo status $? do''ne\n")
        time.sleep(0.5)
        user.type("\x03")
        user.type("echo ag''ain\n")
        user.wait_for("again", seconds=5)
        user.type("exit 7\n")
        expect(user.fvm.wait(timeout=5), 7, "exit status")
        expect(termios.tcgetattr(user.terminal), user.settings, "terminal settings afterwards")


@check("-T: long output arrives completely, also the end")
def check_terminal_output_is_complete(test):
    for _ in range(10):
        with user_of_command(test, "sh", "-c", "seq 20000; printf THE-END") as user:
            numbers = user.wait_for("THE-END").split()
            expect(numbers, [str(number) for number in range(1, 20001)], "numbers")
            expect(user.fvm.wait(timeout=5), 0, "exit status")


@check("-T: pasting more than the terminal takes at once")
def check_terminal_paste(test):
    script = "stty raw -echo; echo ready; head -c 300000 | md5sum"
    with user_of_command(test, "sh", "-c", script) as user:
        user.wait_for("ready")
        text = "0123456789" * 30000
        for start in range(0, len(text), 1000):
            user.type(text[start : start + 1000])
        wanted = subprocess.run(["md5sum"], input=text.encode(), capture_output=True).stdout
        user.wait_for(wanted.decode().split()[0])


@check("-T needs a terminal")
def check_terminal_is_needed(test):
    done = test.run("true", options=["-T"])
    expect((done.returncode, "-T needs a terminal" in done.stderr), (125, True))


@check("without a command there is a shell, in a terminal if we have one")
def check_without_a_command_there_is_a_shell(test):
    with User(test, "run", IMAGE) as user:
        user.type("tty; pwd; shopt login_shell; echo do''ne; exit 5\n")
        shown = user.wait_for("done")
        for wanted in ("/dev/pts/", "/root", "login_shell    \ton"):
            expect(wanted in shown, True, f"{wanted!r} in {shown!r}")
        expect(user.fvm.wait(timeout=5), 5, "exit status")
    piped = test.fvm("run", IMAGE, stdin=b"pwd; tty")
    expect(piped.stdout, "/root\nnot a tty")
    with test.started("shell"):
        expect(test.fvm("exec", "shell", stdin=b"pwd").stdout, "/root")
    expect(test.fvm("run", IMAGE, "--").returncode, 125, "status with a -- and no command")


@check("the launch time is shown to people, not to programs")
def check_the_launch_time_is_shown_to_people(test):
    with User(test, "run", "-t", "30", IMAGE, "--", "sleep", "0.7") as user:
        milliseconds = float(user.wait_for(" ms", seconds=5).split("VM ready in ")[1])
        if not 1 < milliseconds < 600:
            raise CheckFailed(f"{milliseconds} ms for a VM; the command ran for 700")
        expect(user.fvm.wait(timeout=5), 0, "exit status")
    with User(test, "start", IMAGE, "timed") as user:
        user.wait_for("VM ready in ", seconds=5)
        expect(user.fvm.wait(timeout=5), 0, "exit status")
    test.fvm("stop", "timed")
    expect(test.run("true").stderr, "", "messages for a program")
