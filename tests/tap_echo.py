# SPDX-License-Identifier: GPL-2.0-only
"""Gives a VM one end of a new network device as an open file, and has it send back what we send.

Creating the device needs root, so run it as root of its own network: unshare -Urn python3 ...
Usage: tap_echo.py MIB FASTVM_COMMAND...   The VM has to run tests/guests/echo.py.
"""

import fcntl
import os
import socket
import struct
import subprocess
import sys

HOST = "192.168.77.1"
GUEST = "192.168.77.2"
PORT = 5001

# From linux/if_tun.h
TUNSETIFF = 0x400454CA
IFF_TAP = 0x0002
IFF_NO_PI = 0x1000
IFF_VNET_HDR = 0x4000


def open_tap(name):
    tap = os.open("/dev/net/tun", os.O_RDWR)
    request = struct.pack("16sH22x", name.encode(), IFF_TAP | IFF_NO_PI | IFF_VNET_HDR)
    fcntl.ioctl(tap, TUNSETIFF, request)
    subprocess.run(["ip", "address", "add", f"{HOST}/24", "dev", name], check=True)
    subprocess.run(["ip", "link", "set", name, "up"], check=True)
    return tap


def exchange(server, data):
    """Send data to the first client and return what it sends back."""
    connection, _ = server.accept()
    with connection:
        connection.settimeout(20)
        connection.sendall(data)
        connection.shutdown(socket.SHUT_WR)
        received = bytearray()
        while part := connection.recv(1 << 20):
            received += part
    return bytes(received)


def main():
    data = os.urandom(int(sys.argv[1]) << 20)
    tap = open_tap("tap0")
    parameters = f"ip={GUEST}::{HOST}:255.255.255.0::eth0:off PEER={HOST}:{PORT}"
    command = [word.replace("NETWORK_PARAMETERS", parameters) for word in sys.argv[2:]]
    with socket.create_server((HOST, PORT)) as server:
        server.settimeout(20)
        vm = subprocess.Popen(
            [*command, "-n", f"fd:{tap}"], pass_fds=[tap], stdin=subprocess.DEVNULL
        )
        try:
            received = exchange(server, data)
        finally:
            vm.kill()
            vm.wait()
    if received != data:
        sys.exit(f"sent {len(data)} bytes, got {len(received)} back, and they differ")


main()
