# SPDX-License-Identifier: GPL-2.0-only
"""Runs as the first process of a VM: connects to $PEER, reads everything, and sends it back."""

import os
import socket

address, port = os.environ["PEER"].split(":")
with socket.create_connection((address, int(port)), timeout=20) as connection:
    received = []
    while data := connection.recv(1 << 20):
        received.append(data)
    connection.sendall(b"".join(received))
    connection.shutdown(socket.SHUT_WR)
    connection.recv(1)  # until the other side has everything: this VM ends when we exit
