#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Shows in which kernel functions a VM spends its time, from samples that fastvm took.

  build/fastvm -P 70:samples.txt -k VMLINUX ...    one sample every 70 microseconds
  bench/symprof.py VMLINUX samples.txt             VMLINUX has to be the same file, with symbols

"self" is time in the function itself, "inclusive" also counts what it called. The latter needs a
kernel that is built with frame pointers.
"""

import argparse
import bisect
import collections
import subprocess
import sys

KERNEL_START = 0xFFFFFFFF80000000
# Early in the boot, the kernel runs at its physical address.
PHYSICAL_START = 0x1000000
PHYSICAL_END = 1 << 47


class Symbols:
    """The functions of a kernel, by address."""

    def __init__(self, vmlinux):
        listing = subprocess.run(
            ["nm", "-n", vmlinux], stdout=subprocess.PIPE, text=True, check=True
        ).stdout
        fields = [line.split() for line in listing.splitlines()]
        functions = [entry for entry in fields if len(entry) == 3 and entry[1] in "tTwW"]
        if not functions:
            sys.exit(f"{vmlinux} has no symbols: use the kernel from before it was stripped")
        self.addresses = [int(address, 16) for address, _, _ in functions]
        self.names = [name for _, _, name in functions]

    def name(self, address):
        if PHYSICAL_START <= address < PHYSICAL_END:
            address += KERNEL_START
        index = bisect.bisect_right(self.addresses, address) - 1
        if address < KERNEL_START or index < 0:
            return hex(address)
        return self.names[index]

    def call_chain(self, addresses):
        """Names for a sample: where it was, then the return addresses of its callers."""
        # A return address can already belong to the next function, the call itself cannot.
        return [self.name(addresses[0]), *(self.name(address - 1) for address in addresses[1:])]


def print_table(title, counts, total, rows):
    print(f"-- {title}")
    for name, count in counts.most_common(rows):
        print(f"{count:7} {100 * count / total:5.1f}%  {name}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("vmlinux")
    parser.add_argument("samples")
    parser.add_argument("--rows", type=int, default=40, help="per table (default: 40)")
    options = parser.parse_args()
    symbols = Symbols(options.vmlinux)
    with open(options.samples) as lines:
        samples = [[int(word, 16) for word in line.split()] for line in lines if line.strip()]
    if not samples:
        sys.exit(f"{options.samples} has no samples")
    chains = [symbols.call_chain(sample) for sample in samples]
    print(f"{len(chains)} samples")
    itself = collections.Counter(chain[0] for chain in chains)
    print_table("self", itself, len(chains), options.rows)
    if any(len(chain) > 1 for chain in chains):
        inclusive = collections.Counter(name for chain in chains for name in set(chain))
        print_table("inclusive", inclusive, len(chains), options.rows)


if __name__ == "__main__":
    main()
