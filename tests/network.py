# SPDX-License-Identifier: GPL-2.0-only
"""Checks of the network: none, all of the internet, or some servers with --allow."""

import pathlib
import re
import socket
import subprocess
import sys
import time

from harness import GUESTS, ROOT, CheckFailed, check, expect, succeeded

GATEWAY = "10.0.2.2"  # stands for the host in a VM started with "-n user"
SITE = "example.com"
FETCH = ["curl", "-sS", "-m", "20", "-o", "/dev/null", "-w", "%{http_code}"]
MAX_CONNECTIONS = 56  # of a VM at the same time, see src/cli/gatekeeper.c
# Asks the name server for the type of record in the first argument, and prints how many answers
# there are, and the error code.
ASK = """
import socket, struct, sys
name = b"".join(bytes([len(part)]) + part.encode() for part in sys.argv[2].split(".")) + b"\\0"
question = struct.pack(">6H", 7, 0x100, 1, 0, 0, 0) + name + struct.pack(">2H", int(sys.argv[1]), 1)
client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
client.settimeout(5)
client.sendto(question, ("169.254.1.1", 53))
_, flags, _, answers, _, _ = struct.unpack(">6H", client.recv(512)[:12])
print(answers, flags & 15)
"""


def allowing(*servers):
    return [option for server in servers for option in ("--allow", server)]


def blocked(done):
    """What fvm says it has blocked."""
    return re.findall(r"^  (\S+)$", done.stderr, re.MULTILINE)


def allowed_connections(test, allowed, *targets):
    """Which of the targets a VM can connect to, and get an answer from, what was
    blocked, and all that fvm says."""
    script = (GUESTS / "connect.py").read_text()
    done = test.run("python3", "-c", script, "--send", *targets, options=allowing(*allowed))
    return succeeded(done).stdout.split(), blocked(done), done.stderr


@check("--allow reaches this server, and says what else was blocked")
def check_allow_reaches_this_server(test):
    script = f"{' '.join(FETCH)} https://{SITE}; {' '.join(FETCH)} https://www.iana.org"
    done = test.run("sh", "-c", script, options=allowing(SITE))
    expect(done.stdout, "200000", "both status codes")
    expect(blocked(done), ["www.iana.org"], "what was blocked")
    expect("Could not resolve host" in done.stderr, True, "whether curl says why")


@check("--allow without a blocked server says nothing")
def check_allow_without_a_blocked_server(test):
    done = succeeded(test.run(*FETCH, f"https://{SITE}", options=allowing(SITE)))
    expect((done.stdout, done.stderr), ("200", ""))


@check("--allow blocks addresses, other ports and private networks")
def check_allow_blocks_addresses(test):
    with socket.create_server(("0.0.0.0", 0)) as server:
        own = own_address()
        port = server.getsockname()[1]
        targets = ["1.1.1.1:443", f"{SITE}:22", f"{own}:{port}", "169.254.169.254:80"]
        states, names, _ = allowed_connections(test, [SITE], *targets)
        expect(states, ["closed"] * 4)
        expect(sorted(names), ["1.1.1.1", "169.254.169.254", f"{SITE}:22"], "what was blocked")
        # Even if somebody asks for it
        allowed = ["1.1.1.1", f"{own}:{port}", "169.254.169.254", "localtest.me"]
        targets = ["1.1.1.1:80", f"{own}:{port}", "169.254.169.254:80", "localtest.me:80"]
        states, _, messages = allowed_connections(test, allowed, *targets)
        expect(states, ["open"] + ["closed"] * 3, "with all of them allowed")
        private = re.findall(r"blocked (\S+): it leads to this computer", messages)
        expect(sorted(private), sorted(["169.254.169.254", "localtest.me", own]), "private ones")


@check("--allow *.NAME is for everything below it, and only that")
def check_allow_wildcard(test):
    targets = [f"www.{SITE}:80", f"{SITE}:80", f"www.not{SITE}:80"]
    states, names, _ = allowed_connections(test, [f"*.{SITE}"], *targets)
    expect(states, ["open", "closed", "closed"])
    expect(sorted(names), [SITE, f"www.not{SITE}"], "what was blocked")


@check("names are looked up without a word to the outside")
def check_names_are_answered_in_the_vm(test):
    def ask(kind, name):
        return test.output("python3", "-c", ASK, str(kind), name, options=allowing("a.invalid"))

    expect(ask(1, "a.invalid"), "1 0", "an allowed name that does not exist outside")
    expect(ask(28, "a.invalid"), "0 0", "its IPv6 address")
    expect(ask(1, "secret.a.invalid"), "0 3", "a name that is not allowed")


@check("--allow serves more connections at once than there are places")
def check_allow_serves_many_connections(test):
    # Clients that only wait hold on to all places. The others have to get their turn afterwards.
    script = f"""
import socket, threading, time
def connect(index):
    client = socket.create_connection(("{SITE}", 80), timeout=25)
    time.sleep(1)
    client.sendall(b"HEAD / HTTP/1.0\\r\\nHost: {SITE}\\r\\n\\r\\n")
    results[index] = client.recv(4)
results = [None] * {MAX_CONNECTIONS + 10}
threads = [threading.Thread(target=connect, args=[i]) for i in range(len(results))]
for thread in threads: thread.start()
for thread in threads: thread.join()
print(results.count(b"HTTP"))
"""
    expect(test.output("python3", "-c", script, options=allowing(SITE)), str(MAX_CONNECTIONS + 10))


@check("--allow costs no processor time while nothing happens")
def check_allow_is_idle(test):
    with test.started("idle", options=allowing(SITE)) as execute:
        succeeded(execute("getent", "hosts", SITE))  # from here on, processes wait for connections
        script = "sleep 0.3; head -1 /proc/stat; sleep 0.5; head -1 /proc/stat"
        lines = succeeded(execute("sh", "-c", script)).stdout.splitlines()
        busy = [sum(int(ticks) for ticks in line.split()[1:4]) for line in lines]
        if busy[1] - busy[0] > 10:
            raise CheckFailed(f"{busy[1] - busy[0]} ticks of 10 ms in half a second")


@check("--allow works for VMs that stay, and ends with them")
def check_allow_works_for_vms_that_stay(test):
    with test.started("allowed", options=allowing(SITE)) as execute:
        expect(blocked(execute("getent", "hosts", "blocked.invalid")), ["blocked.invalid"])
        done = succeeded(execute(*FETCH, f"https://{SITE}"))
        expect((done.stdout, done.stderr), ("200", ""), "a later command")
        expect(len(gatekeepers(test)), 1, "processes for this")
    deadline = time.monotonic() + 5
    while gatekeepers(test) and time.monotonic() < deadline:
        time.sleep(0.02)
    expect(gatekeepers(test), [], "processes after fvm stop")


def gatekeepers(test):
    """The processes that serve VMs of this test, which is the only one to use this name."""
    found = []
    for process in pathlib.Path("/proc").glob("[0-9]*"):
        try:
            arguments = (process / "cmdline").read_bytes().split(b"\0")
            name = (process / "comm").read_text().strip()
        except OSError:
            continue
        if name == "fvm-gatekeeper" and b"allowed" in arguments:
            found.append(process.name)
    return found


@check("--allow refuses what is not the name of a server")
def check_allow_refuses_bad_names(test):
    for name in [
        "https://a.com",
        "a.com/b",
        "",
        "*",
        "*.",
        "a",
        "a.com:",
        "a.com:0",
        "a.com:x",
        "a.com:65536",
        "A.com",
        "a..",
        ".a.com",
        "a.*.com",
        "a.com:80:90",
    ]:
        done = test.run("true", options=["--allow", name])
        expect((name, done.returncode), (name, 125))
    many = allowing(*(f"a.com:{port}" for port in range(1000, 1014)))
    expect(test.run("true", options=many).returncode, 125, "with too many ports")
    both = ["-n", "user", *allowing(SITE)]
    expect(test.run("true", options=both).returncode, 125, "together with -n")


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
