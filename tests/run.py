#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""End-to-end tests: runs real VMs through a built fvm and checks what comes out."""

import argparse
import concurrent.futures
import multiprocessing
import os
import pathlib
import platform
import random
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True  # no __pycache__ next to the sources

import copying  # noqa: E402, F401 - adds its checks
import forward  # noqa: E402, F401 - adds its checks
import growth  # noqa: E402, F401 - adds its checks
import installation  # noqa: E402, F401 - adds its checks
import keep  # noqa: E402, F401 - adds its checks
import limits  # noqa: E402, F401 - adds its checks
import parallel  # noqa: E402, F401 - adds its checks
import refused  # noqa: E402, F401 - adds its checks
import save  # noqa: E402, F401 - adds its checks
import terminal  # noqa: E402, F401 - adds its checks
import versions  # noqa: E402, F401 - adds its checks
from harness import (  # noqa: E402
    CHECKS,
    GUESTS,
    IMAGE,
    ROOT,
    CheckFailed,
    Tester,
    adopt_orphans,
    check,
    console,
    expect,
    guest_program,
    kill_children,
    missing_requirements,
    succeeded,
    values,
    wait_until_no_children,
)

import images  # noqa: E402, F401 - adds its checks

GATEWAY = "10.0.2.2"  # stands for the host in a VM started with "-n user"

# Commands in a fresh VM


@check("output, errors and exit status arrive separately")
def check_output_errors_and_exit_status_arrive_separately(test):
    done = test.run("sh", "-c", "echo out; echo err >&2; exit 7")
    expect((done.stdout, done.stderr, done.returncode), ("out", "err", 7))


@check("standard input reaches the command")
def check_standard_input_reaches_the_command(test):
    expect(test.output("tr", "a-z", "A-Z", stdin=b"abc\n"), "ABC")


@check("an unknown command gives status 127")
def check_an_unknown_command_gives_status_127(test):
    expect(test.run("nosuch").returncode, 127)


@check("the time limit ends a command with status 124")
def check_the_time_limit_ends_a_command_with_status(test):
    expect(test.run("sleep", 60, options=["-t", 1]).returncode, 124)


@check("the time limit holds when nobody reads the output")
def check_the_time_limit_holds_when_nobody_reads_the(test):
    for command in ("yes", "sleep 1; yes"):
        client = subprocess.Popen(
            [test.fvm_path, "run", "-t", "2", IMAGE, "--", "sh", "-c", command],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
        )
        try:
            expect(client.wait(timeout=10), 124)
        except subprocess.TimeoutExpired:
            raise CheckFailed("still running after 10 s, the limit was 2 s") from None
        finally:
            client.kill()
            client.stdout.close()


@check("the time limit counts copying the directory and the command together")
def check_the_time_limit_counts_copying_the_directory_and(test):
    programs = test.scratch / "slow-programs"
    programs.mkdir()
    slow_tar = programs / "tar"
    slow_tar.write_text(f'#!/bin/sh\nsleep 2\nexec {shutil.which("tar")} "$@"\n')
    slow_tar.chmod(0o755)
    path = {"PATH": f"{programs}:{os.environ['PATH']}"}
    start = time.monotonic()
    done = test.run("sleep", 60, options=["-i", GUESTS, "-t", 3], environment=path)
    expect(done.returncode, 124)
    if time.monotonic() - start > 4:
        raise CheckFailed(f"it took {time.monotonic() - start:.1f} s, the limit was 3 s")


@check("the time limit ends a fork bomb")
def check_the_time_limit_ends_a_fork_bomb(test):
    # The bomb uses up the VM's memory, and Linux then kills processes. If it happened to pick the
    # command itself, that would rightly end with status 137, so only the bomb may be picked.
    protect, unprotect = (f"echo {score} > /proc/self/oom_score_adj" for score in (-1000, 0))
    bomb = f"{protect}; ({unprotect}; :(){{ :|:& }};:); sleep 60"
    expect(test.run("bash", "-c", bomb, options=["-t", 3]).returncode, 124)


@check("a crash of the guest's kernel gives status 125")
def check_a_crash_of_the_guest_kernel_gives_status(test):
    done = test.run("sh", "-c", "echo c > /proc/sysrq-trigger; sleep 9")
    expect(done.returncode, 125)


@check("an unknown image gives status 125")
def check_an_unknown_image_gives_status_125(test):
    expect(test.fvm("run", "nosuch", "--", "true").returncode, 125)


@check("one run does not see the files of another")
def check_one_run_does_not_see_the_files_of(test):
    expect(test.output("sh", "-c", "touch /x; ls /x"), "/x")
    expect(test.output("sh", "-c", "ls /x 2>/dev/null || echo gone"), "gone")


@check("writing more than allowed to the disk gives errors")
def check_writing_more_than_allowed_to_the_disk_gives(test):
    write = "dd if=/dev/zero of=/big bs=1M count=99 conv=fsync"
    expect(test.run("sh", "-c", write, options=["-q", 20]).returncode, 1)
    expect(test.run("sh", "-c", write).returncode, 0, "status with the normal limit")


@check("options that need a number refuse anything else")
def check_options_that_need_a_number_refuse_anything_else(test):
    for value in ("4G", "abc", "", "-1", "99999999999999999999"):
        done = test.run("true", options=["-q", value])
        expect((done.returncode, "-q" in done.stderr), (125, True), f"result of -q '{value}'")


@check("the guest is not offered to run virtual machines itself")
def check_the_guest_is_not_offered_to_run_virtual(test):
    is_offered = r"grep -oE '\b(svm|vmx)\b' /proc/cpuinfo | sort -u"
    expect(test.output("sh", "-c", is_offered), "")
    on_host = subprocess.check_output(["sh", "-c", is_offered], text=True).strip()
    if on_host not in ("svm", "vmx"):
        raise CheckFailed(f"the test finds {on_host!r} on this host, where KVM works")


@check("Linux features that programs rely on")
def check_linux_features_that_programs_rely_on(test):
    upload = test.scratch / "features"
    upload.mkdir()
    shutil.copy(guest_program("ia32"), upload)
    (upload / "features.sh").write_bytes((GUESTS / "features.sh").read_bytes())
    lines = test.output("bash", "features.sh", options=["-i", upload, "-w", "/work"]).splitlines()
    expect(values(lines, "missing"), [], "missing")
    expect(len(values(lines, "tried")), 1, f"complete runs of features.sh in {lines}")


@check("localhost has an address, without any network")
def check_localhost_has_an_address(test):
    script = "import socket; print(socket.create_server(('localhost', 0)).getsockname()[0])"
    start = time.monotonic()
    expect(test.output("python3", "-c", script), "127.0.0.1")
    if time.monotonic() - start > 1:
        raise CheckFailed("it took over a second, as if a name server had been asked")


# A VM that stays


@check("fvm start does not hold on to its caller's output")
def check_fvm_start_does_not_hold_on_to_its(test):
    # Reading the output to its end, as fvm() does, would otherwise take until the VM ends.
    with test.started("quiet"):
        pass


@check("a started VM keeps its files until it is stopped")
def check_a_started_vm_keeps_its_files_until_it(test):
    with test.started("keeper") as execute:
        succeeded(execute("sh", "-c", "echo kept > /root/x"))
        expect(execute("cat", "/root/x").stdout, "kept")
    expect(test.fvm("exec", "keeper", "--", "true").returncode, 125, "status after the stop")


@check("two simultaneous starts with the same name give one VM")
def check_two_simultaneous_starts_with_the_same_name_give(test):
    for number in range(15):
        clients = [
            subprocess.Popen(
                [test.fvm_path, "start", IMAGE, "twin"],
                stdin=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            for _ in range(3)
        ]
        statuses = sorted(client.wait(timeout=20) for client in clients)
        test.fvm("stop", "twin")
        expect(statuses, [0, 125, 125], f"round {number}: exit statuses")
        expect(wait_until_no_children(5), {}, f"round {number}: VMs that nobody can stop")


@check("push and pull copy a directory unchanged")
def check_push_and_pull_copy_a_directory_unchanged(test):
    source, result = test.scratch / "source", test.scratch / "result"
    source.mkdir()
    (source / "file").write_bytes(os.urandom(5 << 20))
    (source / "link").symlink_to("file")
    with test.started("copier"):
        succeeded(test.fvm("push", "copier", source, "/work/copy"))
        succeeded(test.fvm("pull", "copier", "/work/copy", result))
        again = test.fvm("pull", "copier", "/work/copy", result)
    expect(sorted(path.name for path in result.iterdir()), ["file", "link"], "files")
    expect(os.readlink(result / "link"), "file", "link")
    if (source / "file").read_bytes() != (result / "file").read_bytes():
        raise CheckFailed("the file's contents differ")
    expect(again.returncode, 125, "status of a pull into an existing directory")


@check("clients killed in the middle of a transfer do not disturb the next one")
def check_clients_killed_in_the_middle_of_a_transfer(test):
    data = test.scratch / "data"
    data.write_bytes(os.urandom(20 << 20))
    wanted = subprocess.check_output(["md5sum"], stdin=data.open("rb"), text=True).strip()
    with test.started("victim") as execute:
        for number in range(40):
            command = random.choice(["cat >/dev/null", "sleep 50", "cat /dev/zero", "cat"])
            kill_client(test, "victim", command, data)
            answer = execute("md5sum", stdin=data.read_bytes())
            result = (answer.returncode, answer.stdout, answer.stderr)
            expect(result, (0, wanted, ""), f"round {number}, after killing '{command}'")
        # The agent notices it when it next writes or reads, which can take a moment
        deadline = time.monotonic() + 5
        while leftover := execute("sh", "-c", "grep -xE 'cat|sleep' /proc/[0-9]*/comm").stdout:
            expect(time.monotonic() < deadline, True, f"whether these end: {leftover}")


def kill_client(test, name, command, data):
    with data.open("rb") as stdin:
        client = subprocess.Popen(
            [test.fvm_path, "exec", name, "--", "sh", "-c", command],
            stdin=stdin,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    time.sleep(random.uniform(0.01, 0.09))
    client.kill()
    client.wait()


# Snapshots


@check("60 runs get different random numbers")
def check_60_runs_get_different_random_numbers(test):
    command = "cat /proc/sys/kernel/random/uuid; head -c 12 /dev/urandom | od -An -tx1"
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        outputs = pool.map(lambda _: test.output("sh", "-c", command), range(60))
        expect_all_different([line for output in outputs for line in output.splitlines()], 120)


@check("clones of a busy VM: random numbers, clock, kernel warnings")
def check_clones_of_a_busy_vm_random_numbers_clock(test):
    snapshot = test.scratch / "busy.snap"
    options = ["-p", 4, "-m", 512, "-s", snapshot]
    console(test.boot_command("busy-clone.sh", *options, disk=test.copy_disk()), timeout=30)
    if not snapshot.exists():
        raise CheckFailed("the VM took no snapshot")
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        clones = list(pool.map(lambda _: run_busy_clone(test, snapshot), range(60)))
    expect([line for lines in clones for line in values(lines, "problem")], [], "kernel log")
    expect_all_different([number for lines in clones for number in values(lines, "random")], 300)


def run_busy_clone(test, snapshot):
    before = time.time()
    lines = console([test.programs / "fastvm", "-r", snapshot], timeout=30)
    after = time.time()
    expect(values(lines, "finished"), ["clone"], f"last line of {lines[-5:]}")
    [clock] = values(lines, "clock")
    if not before - 2 <= int(clock) <= after + 2:
        raise CheckFailed(f"a clone's clock is {int(clock) - after:.0f} s off")
    return lines


def expect_all_different(numbers, count):
    expect(len(numbers), count, "random numbers")
    expect(len(set(numbers)), count, "different random numbers")


@check("the clock is right")
def check_the_clock_is_right(test):
    error = int(test.output("date", "+%s")) - time.time()
    if abs(error) > 2:
        raise CheckFailed(f"it is {error:.0f} s off")


@check("what a start needs is requested at once, if it is not in the host's memory")
def check_what_a_start_needs_is_requested(test):
    # A copy, because others use the original, and what they use stays in memory. Not in the scratch
    # directory, which may be in memory as a whole.
    snapshot = test.images / f"cold-{test.scratch.name}.snap"

    def is_requested():
        # Ends after 50 ms, and prints what it has done when
        command = [test.programs / "fastvm", "-v", "-r", snapshot, "-W", "50"]
        return any("working set requested" in line for line in console(command, timeout=20))

    try:
        subprocess.run(["cp", "--sparse=always", test.image_file("snap"), snapshot], check=True)
        is_requested()  # records anew, so that nobody writes to the file any more after this
        with open(snapshot) as file:
            os.fsync(file.fileno())
            os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        expect(is_requested(), True, "whether it is requested from the disk")
        expect(is_requested(), False, "whether it is requested although it is in memory")
        expect(test.fvm("run", snapshot, "--", "echo", "ok").stdout, "ok")
    finally:
        snapshot.unlink(missing_ok=True)


@check("a snapshot that no longer fits is made again, once", alone=True)
def check_a_snapshot_that_no_longer_fits_is_made(test):
    test.image_file("key").write_text("stale\n")
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        done = list(pool.map(lambda _: succeeded(test.run("echo", "ok")), range(4)))
    expect([one.stdout for one in done], ["ok"] * 4)
    expect(sum("preparing" in one.stderr for one in done), 1, "snapshots made")


@check("making a snapshot again does not touch the disk of running VMs", alone=True)
def check_making_a_snapshot_again_does_not_touch_the(test):
    with open(test.disk, "rb") as disk_in_use:
        before = os.fstat(disk_in_use.fileno()).st_mtime_ns
        succeeded(test.fvm("image", "snap", IMAGE))
        expect(os.fstat(disk_in_use.fileno()).st_mtime_ns, before, "time of the last change")
    expect(test.output("echo", "ok"), "ok")


@check("8 GB of memory, used right after the start, stays intact")
def check_8_gb_of_memory_used_right_after_the(test):
    cpus, mib = 4, 1500
    available = int(re.search(r"MemAvailable: *(\d+)", read("/proc/meminfo"))[1]) >> 10
    if available < cpus * mib + 1000:
        raise CheckFailed(f"needs {cpus * mib + 1000} MiB of free memory, there are {available}")
    options = ["-p", cpus, "-m", 8192]
    command = test.boot_command(
        "fill_memory.py", *options, interpreter="python3", arguments=f"{cpus} {mib}"
    )
    expect(values(console(command, timeout=90), "intact"), [str(cpus * mib)], "intact MiB")


def read(path):
    return pathlib.Path(path).read_text()


# Network


def connections(test, network, *targets):
    """Which of the targets a VM can connect to: "open" or "closed" for each."""
    probe = (GUESTS / "connect.py").read_text()
    options = ["-n", network] if network else []
    return test.output("python3", "-c", probe, *targets, options=options).split()


def own_address():
    """This host's address on the network that leads to the internet."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.connect(("1.1.1.1", 53))  # sends nothing
        return probe.getsockname()[0]


@check("there is no network by default")
def check_there_is_no_network_by_default(test):
    expect(connections(test, None, "1.1.1.1:443"), ["closed"])
    expect(connections(test, "user", "1.1.1.1:443"), ["open"], "with -n user")


@check("-n user reaches the internet by name")
def check_n_user_reaches_the_internet_by_name(test):
    fetch = ["curl", "-s", "-o", "/dev/null", "-w", "%{http_code}", "https://example.com"]
    expect(test.output(*fetch, options=["-n", "user"]), "200")


@check("-n user reaches neither this host nor private networks")
def check_n_user_reaches_neither_this_host_nor_private(test):
    with socket.create_server(("0.0.0.0", 0)) as server:
        port = server.getsockname()[1]
        host = f"{own_address()}:{port}"
        others = [f"{GATEWAY}:{port}", "169.254.169.254:80", "192.168.1.1:80"]
        expect(connections(test, "user", host, *others), ["closed"] * 4)
        expect(connections(test, "user,lan", host), ["open"], "this host with -n user,lan")


@check("the host's loopback is closed unless asked for")
def check_the_host_loopback_is_closed_unless_asked_for(test):
    with socket.create_server(("127.0.0.1", 0)) as server:
        target = f"{GATEWAY}:{server.getsockname()[1]}"
        expect(connections(test, "user", target), ["closed"], "with -n user")
        expect(connections(test, "user,lan", target), ["closed"], "with -n user,lan")
        expect(connections(test, "user,host-loopback", target), ["open"], "with host-loopback")


@check("a forwarded port leads to a server in the VM")
def check_a_forwarded_port_leads_to_a_server_in(test):
    with socket.create_server(("127.0.0.1", 0)) as unused:
        port = unused.getsockname()[1]
    serve = (
        "import os, socket\n"
        "server = socket.create_server(('', 80))\n"
        "if os.fork() == 0: server.accept()[0].sendall(b'hello from the VM')\n"
    )
    with test.started("server", options=["-n", f"user,fwd={port}:80"]) as execute:
        succeeded(execute("python3", "-c", serve))
        with socket.create_connection(("127.0.0.1", port), timeout=5) as connection:
            expect(connection.makefile("rb").read(), b"hello from the VM")


@check("a network device passed as an open file carries data unchanged")
def check_a_network_device_passed_as_an_open_file(test):
    command = test.boot_command(
        "echo.py", "-m", 1024, interpreter="python3", arguments="NETWORK_PARAMETERS"
    )
    helper = [sys.executable, ROOT / "tests/tap_echo.py", "100"]
    succeeded(
        subprocess.run(
            ["unshare", "-Urn", *helper, *command], capture_output=True, text=True, timeout=60
        )
    )


# Everything around it


@check("a VM program taken over by its guest cannot leave the sandbox")
def check_a_vm_program_taken_over_by_its_guest(test):
    done = subprocess.run(
        [ROOT / "tests/sandbox/run.sh"],
        env={**os.environ, "KERNEL": str(test.programs / "vmlinux")},
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=180,
    )
    succeeded(done)


# Running the checks
#
# Most of them wait more than they compute, so several run at the same time. Each process has
# directories of its own for running VMs and limits, and only sees the VMs that it has started.

worker = {}  # in such a process: its Tester


def start_worker(fvm, scratch):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    adopt_orphans()
    worker["test"] = Tester(fvm, tempfile.mkdtemp(dir=scratch))


def run_check(number):
    """Returns why the check failed, or None, and how many seconds it took."""
    start = time.monotonic()
    reason = None
    try:
        CHECKS[number][1](worker["test"])
        if left := wait_until_no_children(5):
            reason = f"left running: {left}"
    except (CheckFailed, OSError, subprocess.SubprocessError) as error:
        reason = str(error) or repr(error)
    finally:
        kill_children()
    return reason, time.monotonic() - start


def report(name, reason, seconds):
    explanation = f"\n      {reason}" if reason else ""
    print(f"{'FAIL ' if reason else 'ok   '} {name} ({seconds:.1f} s){explanation}", flush=True)
    return reason is None


def run_checks(fvm, scratch, only, jobs):
    """Run the checks whose name contains one of the texts. Returns whether all passed."""
    selected = [n for n, check in enumerate(CHECKS) if any(text in check[0] for text in only)]
    if not selected:
        sys.exit(f"no check has {' or '.join(map(repr, only))} in its name")
    context = multiprocessing.get_context("fork")
    passed = 0
    with concurrent.futures.ProcessPoolExecutor(
        jobs, context, start_worker, (fvm, scratch)
    ) as workers:
        running = {workers.submit(run_check, n): n for n in selected if not CHECKS[n][2]}
        for done in concurrent.futures.as_completed(running):
            passed += report(CHECKS[running[done]][0], *done.result())
        for number in selected:
            if CHECKS[number][2]:
                passed += report(CHECKS[number][0], *workers.submit(run_check, number).result())
    print(f"{passed} passed, {len(selected) - passed} failed")
    return passed == len(selected)


def main():
    default_jobs = max(1, min(8, os.cpu_count() // 2))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fvm", nargs="?", default=ROOT / "build/fvm", help="default: build/fvm")
    parser.add_argument(
        "--only", action="append", metavar="TEXT", help="checks with TEXT in the name; repeatable"
    )
    parser.add_argument(
        "--jobs", type=int, default=default_jobs, help="checks at the same time (%(default)s)"
    )
    options = parser.parse_args()
    if not os.access(options.fvm, os.X_OK):
        sys.exit(f"there is no program {options.fvm}: run make first, or name another fvm")
    if missing := list(missing_requirements()):
        sys.exit("cannot run the tests: " + "; ".join(missing))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # so that the cleanup below runs
    adopt_orphans()
    with tempfile.TemporaryDirectory(prefix="fvm-tests-") as scratch:
        test = Tester(options.fvm, scratch)
        with test.lock_images():
            try:
                test.prepare_image()
                print(f"fvm {test.fvm('version').stdout}, Linux {platform.release()}")
                passed = run_checks(options.fvm, scratch, options.only or [""], options.jobs)
            except subprocess.CalledProcessError as error:
                sys.exit(f"cannot prepare the test image: fvm {error.cmd[1]} failed, see above")
            finally:
                kill_children()
    sys.exit(not passed)


if __name__ == "__main__":
    main()
