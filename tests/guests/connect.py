# SPDX-License-Identifier: GPL-2.0-only
"""Tries TCP connections. Usage: connect.py [--send] ADDRESS:PORT...

Prints "open" or "closed" for each. With --send, it has to answer like a web server to be open.
"""

import socket
import sys
import threading

TIME_LIMIT = 3  # seconds
wants_answer = sys.argv[1] == "--send"
targets = sys.argv[2 if wants_answer else 1 :]
states = {}


def connect(target):
    address, port = target.rsplit(":", 1)
    try:
        with socket.create_connection((address, int(port)), timeout=TIME_LIMIT) as connection:
            if wants_answer:
                connection.sendall(f"HEAD / HTTP/1.0\r\nHost: {address}\r\n\r\n".encode())
                states[target] = "open" if connection.recv(1) else "closed"
            else:
                states[target] = "open"
    except OSError:
        states[target] = "closed"


# All at once, because a blocked connection takes the full three seconds to fail.
threads = [threading.Thread(target=connect, args=[target]) for target in targets]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
print(*(states[target] for target in targets))
