# SPDX-License-Identifier: GPL-2.0-only
"""Tries TCP connections. Usage: connect.py ADDRESS:PORT... Prints "open" or "closed" for each."""

import socket
import sys
import threading

states = {}


def connect(target):
    address, port = target.rsplit(":", 1)
    try:
        socket.create_connection((address, int(port)), timeout=3).close()
        states[target] = "open"
    except OSError:
        states[target] = "closed"


# All at once, because a blocked connection takes the full three seconds to fail.
threads = [threading.Thread(target=connect, args=[target]) for target in sys.argv[1:]]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
print(*(states[target] for target in sys.argv[1:]))
