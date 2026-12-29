# SPDX-License-Identifier: GPL-2.0-only
"""Checks of several commands at the same time in one VM."""

import signal
import subprocess
import time

from harness import check, expect, succeeded


def start(test, *arguments, **more):
    command = [test.fvm_path, *map(str, arguments)]
    return subprocess.Popen(command, stdout=subprocess.PIPE, text=True, **more)


def wait_until(execute, script, seconds=5):
    """Until the script succeeds in the VM."""
    deadline = time.monotonic() + seconds
    while execute("sh", "-c", script).returncode:
        expect(time.monotonic() < deadline, True, f"whether this happens: {script}")
        time.sleep(0.02)


@check("commands in one VM do not wait for each other")
def check_commands_do_not_wait(test):
    with test.started("many"):
        # They can only end together: each waits for the files of all others
        meet = "touch /tmp/{0}; until [ $(ls /tmp | wc -l) = 20 ]; do sleep 0.05; done; echo {0}"
        clients = [start(test, "exec", "many", "--", "sh", "-c", meet.format(n)) for n in range(20)]
        outputs = [client.communicate(timeout=15)[0] for client in clients]
        expect(outputs, [f"{n}\n" for n in range(20)])

        # More than there are places: the rest waits
        clients = [start(test, "exec", "many", "--", "sh", "-c", f"exit {n}") for n in range(100)]
        expect([client.wait(timeout=20) for client in clients], list(range(100)), "exit statuses")

        # Copying in both directions, while a command writes
        source = test.scratch / "to-copy"
        source.mkdir()
        (source / "big").write_bytes(b"0123456789" * 3_000_000)
        pushes = [start(test, "push", "many", source, f"/root/{n}") for n in range(4)]
        expect([push.wait(timeout=20) for push in pushes], [0] * 4, "status of push")
        pulls = [start(test, "pull", "many", f"/root/{n}", test.scratch / f"{n}") for n in range(4)]
        expect([pull.wait(timeout=20) for pull in pulls], [0] * 4, "status of pull")
        for number in range(4):
            copy = (test.scratch / str(number) / "big").read_bytes()
            expect(copy == b"0123456789" * 3_000_000, True, "whether a copy is unchanged")


@check("a command that ignores its input still ends when asked to")
def check_a_command_that_ignores_its_input(test):
    with test.started("deaf") as execute, open("/dev/zero", "rb") as endless:
        begin = time.monotonic()
        limited = start(test, "exec", "-t", 1, "deaf", "--", "sleep", 50, stdin=endless)
        expect(limited.wait(timeout=10), 124, "status with a time limit")
        # Without the agent listening, this would take the 2 more seconds that fvm grants
        expect(time.monotonic() - begin < 2.5, True, "whether the agent killed it")

        script = "echo $$ > /tmp/pid; exec sleep 51"
        client = start(test, "exec", "deaf", "--", "sh", "-c", script, stdin=endless)
        wait_until(execute, "[ -s /tmp/pid ]")
        client.send_signal(signal.SIGKILL)
        wait_until(execute, "! kill -0 $(cat /tmp/pid) 2>/dev/null")


@check("what a command leaves in the background goes on, and leaves no trace when it ends")
def check_background_processes(test):
    with test.started("daemons") as execute:
        leave = "(sleep 0.5; echo done > /tmp/$1) >/dev/null 2>&1 &"
        for number in range(10):
            succeeded(execute("sh", "-c", leave, "sh", str(number)))
        wait_until(execute, "[ $(ls /tmp | wc -l) = 10 ]")
        wait_until(execute, "! grep -l '^State:.Z' /proc/[0-9]*/status")


@check("Linux in the VM kills commands when it needs memory, but not the agent")
def check_who_is_killed_for_memory(test):
    with test.started("full") as execute:
        scores = "cat /proc/self/oom_score_adj /proc/$PPID/oom_score_adj"
        expect(execute("sh", "-c", scores).stdout, "0\n-1000", "scores of a command and the agent")
        use_everything = "x = [bytearray(10**7) for _ in range(10**4)]"
        killed = execute("python3", "-c", use_everything).returncode
        expect(killed in (1, 137), True, f"whether the command failed with {killed}")
        expect(execute("echo", "still here").stdout, "still here")
