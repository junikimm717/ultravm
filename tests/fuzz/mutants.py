#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Plants known bugs in fastvm, one at a time, and checks that the tests here notice."""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# As many fuzzers as this run at once, so that several can try to find the same bug
FUZZER_PROCESSES = 18
OPEN_ADDRESSES = "3702259455 addresses open"


@dataclass
class Mutant:
    """A bug, planted by replacing text that occurs exactly once in a file of src/vmm."""

    name: str
    file: str = ""
    original: str = ""
    replacement: str = ""


DEVICE_MUTANTS = [
    Mutant(
        "guest memory: no length check",
        "guest_memory.c",
        "offset < end && length <= end - offset ?",
        "offset < end ?",
    ),
    Mutant(
        "guest memory: off by one",
        "guest_memory.c",
        "length <= end - offset ?",
        "length <= end - offset + 1 ?",
    ),
    Mutant(
        "ring: next index not wrapped",
        "virtio_ring.c",
        "index = descriptor.next % ring->size;",
        "index = descriptor.next;",
    ),
    Mutant("ring: segment limit ignored", "virtio_ring.c", "i < max_segments;", ";"),
    Mutant(
        "disk: header length unchecked",
        "virtio_blk.c",
        "chain.count < 2 || chain.segments[0].iov_len < sizeof(struct virtio_blk_outhdr)",
        "chain.count < 2",
    ),
    Mutant(
        "disk: request range unchecked on a private copy",
        "virtio_blk.c",
        "sector <= disk->sectors && length <= (disk->sectors - sector) * SECTOR_SIZE;",
        "sector <= disk->sectors;",
    ),
    Mutant(
        "net receive: frame length unchecked",
        "virtio_net.c",
        "length < ETH_HLEN || length > MAX_FRAME_SIZE",
        "length < ETH_HLEN",
    ),
    Mutant(
        "net receive: header buffer length unchecked",
        "virtio_net.c",
        "chain.count < 1 || chain.segments[0].iov_len < NET_HEADER_SIZE",
        "chain.count < 1",
    ),
    Mutant(
        "net transmit: frame length unchecked",
        "virtio_net.c",
        "length < NET_HEADER_SIZE + ETH_HLEN || length > NET_HEADER_SIZE + MAX_FRAME_SIZE",
        "length < NET_HEADER_SIZE + ETH_HLEN",
    ),
    Mutant(
        "race: descriptor length read twice",
        "virtio_ring.c",
        "chain->segments[i].iov_len = descriptor.len;",
        "chain->segments[i].iov_len = *(volatile uint32_t *)&ring->descriptors[index].len;",
    ),
    Mutant(
        "channel: control message length unchecked",
        "virtio_console.c",
        "chain.count > 0 && chain.segments[0].iov_len >= sizeof message",
        "chain.count > 0",
    ),
    Mutant(
        "channel: control reply length unchecked",
        "virtio_console.c",
        "bool fits = chain.count > 0 && chain.segments[0].iov_len >= size;",
        "bool fits = chain.count > 0;",
    ),
    Mutant(
        "channel: number of waiting messages not limited",
        "virtio_console.c",
        "channel->message_count < MAX_CONTROL_MESSAGES",
        "channel->message_count < 64",
    ),
    Mutant(
        "channel: offset kept for the wrong buffer",
        "virtio_console.c",
        "first < chain->count && skip >=",
        "skip >=",
    ),
    Mutant(
        "channel: more data than the buffer can hold",
        "virtio_console.c",
        "received = readv(",
        "chain.segments[0].iov_len += 64;\n\t\t\treceived = readv(",
    ),
    Mutant(
        "registers: queue number unchecked",
        "virtio_mmio.c",
        "if (device->selected_queue >= queue_count(device))\n\t\treturn;",
        "",
    ),
    Mutant(
        "registers: device number cut to 32 bits",
        "exits.c",
        "index >= (uint64_t)devices.count",
        "(int)index >= devices.count",
    ),
]

EGRESS_MUTANTS = [
    Mutant(
        "fragments accepted",
        "egress_filter.c",
        "protocol != IPPROTO_TCP || is_fragment ||",
        "protocol != IPPROTO_TCP ||",
    ),
    Mutant(
        "SYN test wrong", "egress_filter.c", "(TCP_SYN | TCP_ACK)) != TCP_SYN", "0xff) != TCP_SYN"
    ),
    Mutant(
        "any port on the DNS address",
        "egress_filter.c",
        " &&\n\t\t    destination_port == DNS_PORT",
        "",
    ),
    Mutant("172.16.0.0/12 too narrow", "egress_filter.c", "{0xac100000, 12}", "{0xac100000, 16}"),
    Mutant(
        "host addresses forgotten",
        "egress_filter.c",
        "egress_filter.host_addresses[i] == address",
        "false",
    ),
    Mutant(
        "IPv6 let through",
        "egress_filter.c",
        "return false; // above all IPv6",
        "return true; // above all IPv6",
    ),
    Mutant(
        "TCP header length unchecked", "egress_filter.c", " || payload_length < MIN_TCP_HEADER", ""
    ),
]


def plant(mutant: Mutant, directory: Path) -> Path:
    """Copy the sources to a directory, with the bug. Returns their new place."""
    sources = directory / "vmm"
    shutil.copytree(ROOT / "src/vmm", sources)
    if mutant.file:
        path = sources / mutant.file
        text = path.read_text()
        if text.count(mutant.original) != 1:
            sys.exit(f"{mutant.name}: the text to replace is not exactly once in {mutant.file}")
        path.write_text(text.replace(mutant.original, mutant.replacement))
    return sources


def compile_test(test: str, sources: Path, directory: Path) -> None:
    """Have the Makefile build a test program from other sources, into another directory."""
    command = ["make", "-s", "-C", ROOT, f"VMM={sources}", f"TESTS={directory}", directory / test]
    # The planted bugs cause warnings
    done = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if done.returncode:
        sys.exit(f"cannot compile {test}:\n{done.stdout}")


class FuzzerRun:
    """One attempt to find a planted bug in the device code."""

    def __init__(self, mutant: Mutant, directory: Path, seconds: int) -> None:
        self.mutant = mutant
        corpus = ROOT / "build/corpus"
        environment = []
        if "race" in mutant.name:
            corpus = ROOT / "build/corpus-race"
            environment = ["RACE=1"]
        elif mutant.name.startswith("channel"):
            corpus = ROOT / "build/corpus-channel"
            environment = ["CHANNEL=1"]
        own_corpus = directory / "corpus"
        if corpus.exists():
            shutil.copytree(corpus, own_corpus)
        else:
            own_corpus.mkdir()
        options = ["-max_len=2048", "-len_control=20", "-timeout=10"]
        self.process = subprocess.Popen(
            ["env", *environment, "timeout", str(seconds + 20), directory.parent / "devices"]
            + [f"-max_total_time={seconds}", *options, own_corpus],
            cwd=directory,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

    def finding(self) -> str | None:
        """Wait for the end. Returns what was found, if anything."""
        output = self.process.communicate()[0].decode(errors="replace")
        problems = re.findall(r"^(?:SUMMARY.*|.*runtime error.*)$", output, re.MULTILINE)
        if problems:
            return re.sub(r"/\S*/(?=vmm/|devices)", "", problems[-1])[:90]
        if "Done " not in output:
            sys.exit(f"{self.mutant.name}: the fuzzer did not finish:\n{output[-500:]}")
        return None


def start_fuzzers(mutant: Mutant, directory: Path, seconds: int, attempts: int) -> list[FuzzerRun]:
    directory.mkdir()
    sources = plant(mutant, directory)
    compile_test("devices", sources, directory)
    runs = []
    for attempt in range(attempts):
        own_directory = directory / str(attempt)
        own_directory.mkdir()
        runs.append(FuzzerRun(mutant, own_directory, seconds))
    return runs


def test_devices(name_part: str, seconds: int, work: Path) -> bool:
    mutants = [mutant for mutant in DEVICE_MUTANTS if name_part in mutant.name]
    controls = [Mutant("no planted bug"), Mutant("no planted bug, race")]
    attempts = max(1, FUZZER_PROCESSES // (len(mutants) + len(controls)))
    runs = {}
    for index, mutant in enumerate(mutants + controls):
        runs[mutant.name] = start_fuzzers(mutant, work / str(index), seconds, attempts)
    is_good = True
    for mutant in mutants + controls:
        findings = [run.finding() for run in runs[mutant.name]]
        found = [finding for finding in findings if finding]
        is_control = mutant in controls
        is_good &= bool(found) != is_control
        verdict = found[0] if found else "nothing found"
        print(f"{mutant.name:52} {verdict} ({len(found)} of {attempts} attempts)", flush=True)
    return is_good


def egress_test_notices(mutant: Mutant, directory: Path) -> bool:
    directory.mkdir()
    sources = plant(mutant, directory)
    compile_test("egress", sources, directory)
    result = subprocess.run([directory / "egress"], capture_output=True, text=True)
    return result.returncode != 0 or OPEN_ADDRESSES not in result.stdout


def test_egress(name_part: str, work: Path) -> bool:
    mutants = [mutant for mutant in EGRESS_MUTANTS if name_part in mutant.name]
    mutants.append(Mutant("no planted bug"))
    directories = [work / str(index) for index in range(len(mutants))]
    is_good = True
    with ThreadPoolExecutor() as executor:
        results = executor.map(egress_test_notices, mutants, directories)
        for mutant, noticed in zip(mutants, results, strict=True):
            is_good &= noticed == bool(mutant.file)
            print(f"{mutant.name:52} {'noticed' if noticed else 'nothing found'}", flush=True)
    return is_good


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test", choices=["devices", "egress"], help="which test to check")
    parser.add_argument("--only", default="", metavar="TEXT", help="bugs with this in their name")
    parser.add_argument("--seconds", type=int, default=40, help="how long each fuzzer runs")
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        if arguments.test == "devices":
            is_good = test_devices(arguments.only, arguments.seconds, Path(work))
        else:
            is_good = test_egress(arguments.only, Path(work))
    sys.exit(0 if is_good else 1)


if __name__ == "__main__":
    main()
