# SPDX-License-Identifier: GPL-2.0-only
"""Fills most of the memory with data that differs everywhere, and checks that it is still there.

Runs as the first process, while Linux still prepares memory in the background. Pages that it
hands out twice or clears too late show up here. Usage: fill_memory.py CPUS MIB_PER_CPU
"""

import hashlib
import os
import sys

MIB = 1 << 20


def expected(cpu, number):
    return hashlib.shake_128(b"%d %d" % (cpu, number)).digest(MIB)


def fill_and_check(cpu, mib):
    os.sched_setaffinity(0, [cpu])
    blocks = [expected(cpu, number) for number in range(mib)]
    return all(block == expected(cpu, number) for number, block in enumerate(blocks))


def main():
    cpus, mib = map(int, sys.argv[1:])
    children = []
    for cpu in range(cpus):
        child = os.fork()
        if not child:
            os._exit(0 if fill_and_check(cpu, mib) else 1)
        children.append(child)
    good = sum(os.waitpid(child, 0)[1] == 0 for child in children)
    print(f"intact {good * mib}", flush=True)
    os.system("stty -F /dev/console sane")  # waits for the console: the VM ends when we exit


main()
