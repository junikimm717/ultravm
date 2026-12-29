# SPDX-License-Identifier: GPL-2.0-only
"""Checks of "fvm forward": reaching servers in a VM that has no network."""

import contextlib
import hashlib
import os
import signal
import socket
import subprocess
import threading
import time

from harness import check, expect, succeeded

# Sends back what it gets, and ends when the client does
ECHO = """
import socket, sys, threading
def serve(client):
    while data := client.recv(65536): client.sendall(data)
    client.close()
server = socket.create_server((sys.argv[1], int(sys.argv[2])), family=int(sys.argv[3]))
while True: threading.Thread(target=serve, args=(server.accept()[0],), daemon=True).start()
"""
IPV4, IPV6 = int(socket.AF_INET), int(socket.AF_INET6)
MAX_CONNECTIONS = 64


def free_port():
    with socket.create_server(("127.0.0.1", 0)) as unused:
        return unused.getsockname()[1]


def start_echo(execute, address, port, family=IPV4):
    succeeded(execute("sh", "-c", "cat > /tmp/echo.py", stdin=ECHO.encode()))
    start = f"python3 /tmp/echo.py {address} {port} {family} >/dev/null 2>&1 & sleep 0.3"
    succeeded(execute("sh", "-c", start))


@contextlib.contextmanager
def forwarded(test, name, *ports):
    """While "fvm forward" runs. It is ready when it has said where each port leads."""
    command = [test.fvm_path, "forward", name, *map(str, ports)]
    with subprocess.Popen(command, stderr=subprocess.PIPE, text=True) as client:
        try:
            for _ in ports:
                expect("leads to" in client.stderr.readline(), True, "whether it is ready")
            yield client
        finally:
            client.kill()


def exchange(port, data):
    """What an echo server sends back."""
    with socket.create_connection(("127.0.0.1", port), timeout=20) as connection:

        def send():
            connection.sendall(data)
            connection.shutdown(socket.SHUT_WR)

        threading.Thread(target=send, daemon=True).start()
        received = bytearray()
        while part := connection.recv(1 << 20):
            received += part
    return bytes(received)


def expect_echo(port, size):
    data = os.urandom(size)
    same = hashlib.sha256(exchange(port, data)).digest() == hashlib.sha256(data).digest()
    expect(same, True, f"whether {size} bytes came back unchanged")


def expect_nothing(port):
    """The connection ends without an answer."""
    with contextlib.suppress(ConnectionResetError):
        expect(exchange(port, b"hello"), b"", "answer of a port that leads nowhere")


def pids_of_agent(execute):
    """Its main process comes first, then the one for direct connections, then its children, but
    without the one that runs this command."""
    script = "grep -l '^Name:.agent' /proc/[0-9]*/status | grep -o '[0-9]*' | grep -vx $PPID"
    return sorted(succeeded(execute("sh", "-c", script)).stdout.split(), key=int)


@check("fvm forward: data arrives unchanged, without any network")
def check_forward(test):
    port, second = free_port(), free_port()
    with test.started("served") as execute:
        start_echo(execute, "127.0.0.1", 8000)
        start_echo(execute, "::1", 9000, IPV6)
        expect(succeeded(test.fvm("forward", "served")).stdout, "8000\n9000", "list of ports")
        with forwarded(test, "served", f"{port}:8000", f"{second}:9000"):
            for size in (0, 1, 65536, 50_000_000):
                expect_echo(port, size)
            expect_echo(second, 100_000)
            # Not in each other's way, nor in that of a command
            waiting = socket.create_connection(("127.0.0.1", port))
            expect(execute("echo", "meanwhile").stdout, "meanwhile")
            threads = [
                threading.Thread(target=exchange, args=(port, b"x" * 300_000)) for _ in range(20)
            ]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join(timeout=20)
                expect(thread.is_alive(), False, "whether a connection hangs")
            waiting.sendall(b"still there")
            expect(waiting.recv(99), b"still there")
        online = execute("curl", "-s", "-m", "2", "https://1.1.1.1")
        expect(online.returncode != 0, True, "whether the VM has no internet")


@check("fvm forward: more connections than there are places")
def check_forward_limit(test):
    port = free_port()
    with test.started("crowded") as execute:
        start_echo(execute, "127.0.0.1", 8000)
        with forwarded(test, "crowded", f"{port}:8000"):
            for _ in range(2):  # the places have to become free again
                clients = []
                for _ in range(MAX_CONNECTIONS + 10):
                    client = socket.create_connection(("127.0.0.1", port))
                    client.settimeout(0.2)  # those without a place wait
                    client.sendall(b"hello")
                    clients.append(client)
                served = 0
                for client in clients:
                    with contextlib.suppress(OSError):
                        served += client.recv(9) == b"hello"
                # fvm uses one itself, to notice when the VM ends
                expect(served, MAX_CONNECTIONS - 1, "connections at the same time")
                for client in clients:
                    client.close()
                time.sleep(0.5)
            expect_echo(port, 1000)


@check("fvm forward: ends with the VM, and says what is wrong")
def check_forward_ends(test):
    port = free_port()
    with test.started("short"):
        with forwarded(test, "short", f"{port}:8000") as client:
            expect_nothing(port)
            expect("nobody listens" in client.stderr.readline(), True, "the explanation")
            taken = test.fvm("forward", "short", port)
            expect((taken.returncode, str(port) in taken.stderr), (125, True), "port in use")
            test.fvm("stop", "short")
            expect(client.wait(timeout=5), 0, "status when the VM has ended")
    for wrong in ("0", "65536", "x", "80:", ":80", "-1", "80x", "1:2:3"):
        expect(test.fvm("forward", "nosuch", wrong).returncode, 125, f"status for {wrong}")
    expect(test.fvm("forward", "nosuch").returncode, 125, "status for an unknown VM")


@check("fvm forward: a VM cannot open connections itself")
def check_vm_cannot_connect(test):
    attack = """
import socket
for port in (22, 80, 1024, 0x10000, 0x10001, 0x10002):
    for address in (2, 0, 1):
        s = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
        s.settimeout(1)
        try:
            s.connect((address, port))
            if address == 2: print("connected to the host", port)
        except OSError as error: pass
print("done")
"""
    port = free_port()
    with test.started("hostile") as execute:
        start_echo(execute, "127.0.0.1", 8000)
        with forwarded(test, "hostile", f"{port}:8000") as client:
            tried = succeeded(execute("python3", "-c", attack))
            expect(tried.stdout, "done")
            expect_echo(port, 100_000)
            # Without its service, the VM only harms itself
            succeeded(execute("sh", "-c", "kill -9 " + " ".join(pids_of_agent(execute)[1:])))
            expect(client.wait(timeout=5), 0, "status without the service")
        expect(execute("true").returncode, 125, "status of a command without the service")


@check("fvm forward: a client that is killed leaves no trace")
def check_forward_killed(test):
    port = free_port()
    with test.started("again") as execute:
        start_echo(execute, "127.0.0.1", 8000)
        for _ in range(3):
            with forwarded(test, "again", f"{port}:8000") as client:
                connection = socket.create_connection(("127.0.0.1", port))
                connection.sendall(b"hello")
                expect(connection.recv(9), b"hello")
                client.send_signal(signal.SIGKILL)
                client.wait()
                connection.settimeout(5)
                with contextlib.suppress(ConnectionResetError):
                    expect(connection.recv(9), b"", "what a client gets after that")
        listed = succeeded(test.fvm("forward", "again", timeout=5)).stdout
        expect(listed, "8000", "list of ports")
        with forwarded(test, "again", f"{port}:8000"):
            for _ in range(200):
                exchange(port, b"hello")
        time.sleep(0.3)
        expect(len(pids_of_agent(execute)), 2, "processes of the agent")
