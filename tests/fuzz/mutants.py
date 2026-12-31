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
from functools import partial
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
        "disk: length of a discard request unchecked",
        "virtio_blk.c",
        "count != 1 || data->iov_len != sizeof(area) ||",
        "count != 1 ||",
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
        "chain.count > 0 && chain.segments[0].iov_len >= sizeof(message)",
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
        "direct: header of the guest's packets unchecked",
        "virtio_vsock.c",
        "chain.count > 0 && chain.segments[0].iov_len >= HEADER_SIZE",
        "chain.count > 0",
    ),
    Mutant(
        "direct: room for our header unchecked",
        "virtio_vsock.c",
        "chain.count < 1 || chain.segments[0].iov_len < HEADER_SIZE",
        "chain.count < 1",
    ),
    Mutant(
        "direct: more data than fits is accepted",
        "virtio_vsock.c",
        "bool fits = length <= VSOCK_BUFFER_SIZE - waiting_bytes(connection);",
        "bool fits = true;",
    ),
    Mutant(
        "direct: position in the buffer not wrapped",
        "virtio_vsock.c",
        "uint32_t position = connection->received % VSOCK_BUFFER_SIZE;",
        "uint32_t position = connection->received;",
    ),
    Mutant(
        "direct: number of waiting resets not limited",
        "virtio_vsock.c",
        "\tif (vsock.reset_count < VSOCK_MAX_RESETS)\n\t\tvsock.resets[",
        "\tif (vsock.reset_count < 4096)\n\t\tvsock.resets[",
    ),
    Mutant(
        "free memory: blocks outside of RAM",
        "changes.c",
        "\t\tif (!block)\n\t\t\tcontinue;\n",
        "\t\tif (!block)\n\t\t\tblock = guest_memory.base + page * PAGE_SIZE;\n",
    ),
    Mutant(
        "free memory: place of the list unchecked",
        "changes.c",
        "list = guest_pointer(address, (1 + (uint64_t)count) * sizeof(*list));",
        "",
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

DIRECT_MUTANTS = [
    Mutant(
        "guest gets more than it can take",
        "virtio_vsock.c",
        "uint32_t left = guest_credit(connection), room = 0;",
        "uint32_t left = 1 << 20, room = 0;",
    ),
    Mutant(
        "contradictory credit believed",
        "virtio_vsock.c",
        "if (on_the_way >= connection->guest_buffer_size)",
        "if (on_the_way == connection->guest_buffer_size)",
    ),
    Mutant(
        "more data than fits is accepted",
        "virtio_vsock.c",
        "|| !is_there || !fits)",
        "|| !is_there)",
    ),
    Mutant(
        "announced length believed",
        "virtio_vsock.c",
        "|| !is_there || !fits)",
        "|| !fits)",
    ),
    Mutant(
        "data accepted before the connection is",
        "virtio_vsock.c",
        "if (!connection->is_open || connection->guest_is_done",
        "if (connection->guest_is_done",
    ),
    Mutant(
        "other programs of the guest may take part",
        "virtio_vsock.c",
        "header->src_port != VSOCK_AGENT_PORT ||",
        "",
    ),
    Mutant(
        "unknown packets not answered",
        "virtio_vsock.c",
        "if (header->op != VIRTIO_VSOCK_OP_RST)\n\t\t\tqueue_reset",
        "if (0)\n\t\t\tqueue_reset",
    ),
    Mutant(
        "port numbers used twice",
        "virtio_vsock.c",
        "vsock.next_host_port++;",
        "0x10000 + i;",
    ),
    Mutant(
        "client does not learn that the guest is done",
        "virtio_vsock.c",
        "shutdown(connection->fd, SHUT_WR);",
        "",
    ),
    Mutant(
        "guest does not learn that the client is done",
        "virtio_vsock.c",
        "connection->to_tell |= TELL_DONE;",
        "",
    ),
    Mutant(
        "data for a client that left not counted",
        "virtio_vsock.c",
        "connection->received += length;\n\t\tconnection->passed_on += length;",
        "",
    ),
    Mutant(
        "busy waiting for a client that left",
        "virtio_vsock.c",
        "return *events || !connection->client_is_gone;",
        "return true;",
    ),
    Mutant(
        "last words of the guest lost when it gives up",
        "virtio_vsock.c",
        "if (!connection->guest_is_done || !waiting_bytes(connection)) {",
        "if (true) {",
    ),
    Mutant(
        "guest not told about all ends",
        "virtio_vsock.c",
        "if (vsock.reset_count == VSOCK_MAX_RESETS)\n\t\t\treturn;",
        "",
    ),
    Mutant(
        "places kept by a guest that never accepts",
        "virtio_vsock.c",
        "if (connection->client_is_gone && !connection->is_open)",
        "if (false)",
    ),
    Mutant(
        "thread sleeps through a reset of the driver",
        "virtio_mmio.c",
        "(is_ready || !status)",
        "is_ready",
    ),
    Mutant(
        "clients survive a reset of the driver",
        "virtio_vsock.c",
        "\t\t\tclose(vsock.connections[i].fd);",
        "\t\t\t;",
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
    Mutant(
        "172.16.0.0/12 too narrow", "internal_networks.h", "{0xac100000, 12}", "{0xac100000, 16}"
    ),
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


SNAPSHOT_MUTANTS = [
    Mutant("lists of CPUs too long", "snapshot_file.c", "if (!vcpus_are_possible())", "if (0)"),
    Mutant("another amount of memory", "layers.c", "first.ram_size != start->ram_size ||", ""),
    Mutant("another number of CPUs", "layers.c", "|| first.vcpu_count != start->vcpu_count)", ")"),
    Mutant("another number of layers", "layers.c", "if (table->count != older_count)", "if (0)"),
    Mutant(
        "too many disk blocks",
        "layers.c",
        "if (snapshot.header->disk_block_count > MAX_DISK_BLOCKS)",
        "if (0)",
    ),
    Mutant(
        "layer that does not exist",
        "layers.c",
        "if (layer < 1 || (uint32_t)layer > layers.table.count)",
        "if (0)",
    ),
    Mutant(
        "page outside of the memory",
        "layers.c",
        "else if (page >= guest_memory.size / PAGE_SIZE)",
        "else if (0)",
    ),
    Mutant(
        "disk bigger than its file",
        "snapshot_restore.c",
        "if (device->disk.sectors > (uint64_t)identity.size / SECTOR_SIZE)",
        "if (0)",
    ),
    Mutant(
        "disks chosen by the snapshot",
        "snapshot_restore.c",
        "return connections->disks[number];",
        "return NULL;",
    ),
    Mutant("queue too long", "saved_devices.c", "saved->queues[i].size > QUEUE_SIZE ||", ""),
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
        elif mutant.name.startswith("direct"):
            corpus = ROOT / "build/corpus-direct"
            environment = ["DIRECT=1"]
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


def notices(test: str, mutant: Mutant, directory: Path) -> bool:
    directory.mkdir()
    sources = plant(mutant, directory)
    compile_test(test, sources, directory)
    if test == "egress":  # takes minutes on slow computers, which says nothing about a bug
        result = subprocess.run([directory / test], capture_output=True, text=True, timeout=1200)
        return result.returncode != 0 or OPEN_ADDRESSES not in result.stdout
    try:
        return subprocess.run([directory / test], capture_output=True, timeout=300).returncode != 0
    except subprocess.TimeoutExpired:
        return True  # some bugs let it wait forever


def test_checks(test: str, all_mutants: list[Mutant], name_part: str, work: Path) -> bool:
    """For the tests that are ordinary programs, not fuzzers."""
    mutants = [mutant for mutant in all_mutants if name_part in mutant.name]
    mutants.append(Mutant("no planted bug"))
    directories = [work / str(index) for index in range(len(mutants))]
    is_good = True
    with ThreadPoolExecutor() as executor:
        results = executor.map(partial(notices, test), mutants, directories)
        for mutant, noticed in zip(mutants, results, strict=True):
            is_good &= noticed == bool(mutant.file)
            print(f"{mutant.name:52} {'noticed' if noticed else 'nothing found'}", flush=True)
    return is_good


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "test", choices=["devices", "vsock", "snapshot", "egress"], help="which test to check"
    )
    parser.add_argument("--only", default="", metavar="TEXT", help="bugs with this in their name")
    parser.add_argument("--seconds", type=int, default=40, help="how long each fuzzer runs")
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        if arguments.test == "devices":
            is_good = test_devices(arguments.only, arguments.seconds, Path(work))
        elif arguments.test == "vsock":
            is_good = test_checks("vsock", DIRECT_MUTANTS, arguments.only, Path(work))
        elif arguments.test == "snapshot":
            is_good = test_checks("snapshot", SNAPSHOT_MUTANTS, arguments.only, Path(work))
        else:
            is_good = test_checks("egress", EGRESS_MUTANTS, arguments.only, Path(work))
    sys.exit(0 if is_good else 1)


if __name__ == "__main__":
    main()
