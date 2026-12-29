#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-only
"""A program that is warmed up before the snapshot is taken.

Everything above take_snapshot() happens once. Every VM that is started from the snapshot
continues right after it, with numpy loaded and the matrix ready.
"""

import json
import os
import random
import time
import uuid

import numpy as np


def take_snapshot():
    with open("/sys/kernel/fastvm/snapshot", "w") as control:
        control.write("1")


matrix = np.random.default_rng(1).random((200, 200))
np.linalg.inv(matrix)  # the first call loads and sets up the linear algebra library

take_snapshot()

# The kernel gives every VM its own random numbers, so os.urandom() and uuid are safe. Python's
# own generator got its seed before the snapshot, so all VMs would continue it in the same way.
before_seeding = random.random()
random.seed()

start = time.perf_counter()
np.linalg.inv(matrix)
milliseconds = (time.perf_counter() - start) * 1000

result = {
    "random_before_seeding": before_seeding,
    "random": random.random(),
    "urandom": os.urandom(6).hex(),
    "uuid": str(uuid.uuid4()),
    "time": time.time(),
    "inversion_ms": round(milliseconds, 2),
}
print(json.dumps(result), flush=True)
