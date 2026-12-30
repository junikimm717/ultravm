# SPDX-License-Identifier: GPL-2.0-only
"""Makes the disk of an image, and the snapshot of a VM that has booted from it."""

import contextlib
import ctypes
import fcntl
import os
import re
import secrets
import signal
import socket
import subprocess
import sys
import threading

from image_common import IMAGES, PROGRAMS, die, persist, run, say, work_directory
from image_download import write_small_initramfs

KERNEL_OPTIONS = "console=ttyS0 quiet reboot=t panic=-1"
DISK_KERNEL_OPTIONS = KERNEL_OPTIONS + " root=/dev/vda rw init=/fastvm/init"
# What passt tells a VM by DHCP. The addresses are those in src/vmm/egress_filter.h.
NETWORK_KERNEL_OPTION = "ip=10.0.2.15::10.0.2.2:255.255.255.0::eth0:off:169.254.1.1"
BOOT_TIME_LIMIT = 600  # seconds, including services and warm.sh. The disk may be manipulated
PR_SET_PDEATHSIG = 1
LIBC = ctypes.CDLL(None)


def check_filesystem(disk):
    """Repair what an unclean shutdown leaves behind. Returns whether the disk is good now."""
    command = ["e2fsck", "-fy", disk]
    try:
        result = subprocess.run(command, capture_output=True, check=False)
    except FileNotFoundError:
        die("e2fsck is needed but not installed")
    return result.returncode <= 1


def is_noise(line):
    """Kernel messages, and the name servers that the kernel prints without being asked."""
    if "Kernel panic" in line:
        return False
    return not line or re.match(r"\[ *\d+\.\d+\]", line) or "nameserver" in line


def end_with_parent():
    """Runs in a new process: it is killed when we end, even if we get killed ourselves."""
    LIBC.prctl(PR_SET_PDEATHSIG, signal.SIGKILL)


def stop_late_vm(vm, time_limit):
    say(f"the VM is not ready after {time_limit // 60} minutes, so it is stopped")
    vm.kill()


def run_vm(arguments, report=None, keep_open=(), time_limit=None):
    """Run a VM until it ends, and show its console on stderr.

    With a report, return what comes after "REPORT: " on the console, or None if nothing did.
    """
    command = [PROGRAMS / "fastvm", "-k", PROGRAMS / "vmlinux", *arguments]
    if sandbox := os.environ.get("FVM_SANDBOX"):
        command += ["-S", sandbox]
    result = None
    with (
        subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            preexec_fn=end_with_parent,
            pass_fds=keep_open,
        ) as vm,
        contextlib.ExitStack() as on_exit,
    ):
        on_exit.callback(vm.kill)  # if we are interrupted: Popen would wait for its end
        if time_limit:
            timer = threading.Timer(time_limit, stop_late_vm, (vm, time_limit))
            timer.start()
            on_exit.callback(timer.cancel)
        for raw_line in vm.stdout:
            line = raw_line.decode(errors="replace").rstrip()
            if report and line.startswith(report + ": "):
                result = line.removeprefix(report + ": ")
            elif not is_noise(line) and not line.startswith("fastvm: snapshot saved"):
                print("  " + line, file=sys.stderr)
        vm.wait()
    if vm.returncode < 0:
        say(f"the VM was killed by signal {-vm.returncode}")
    elif vm.returncode > 0:
        say(f"the VM failed: fastvm ended with exit status {vm.returncode}")
    return result


# ---- Images and recipes


class Image:
    """The files of one image, see the top of fvm-image. Those in VMS belong to a single VM."""

    def __init__(self, name, directory=IMAGES):
        if not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,60}", name):
            die(f"{name!r} cannot be the name of an image: use letters, digits and _ . -")
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.name = name
        self.is_shared = directory == IMAGES
        self.disk = directory / f"{name}.ext4"
        self.snapshot = directory / f"{name}.snap"
        self.key = directory / f"{name}.key"
        self.recipe = directory / f"{name}.recipe"
        self.lock = directory / f"{name}.lock"

    def must_exist(self):
        if not self.disk.exists():
            kind, command = ("image", "fvm image ls") if self.is_shared else ("VM", "fvm ls")
            die(f"there is no {kind} named {self.name} (to see all: {command})")

    def remove_snapshot(self):
        # The key first: whoever finds it uses the snapshot, and otherwise waits for the lock
        self.key.unlink(missing_ok=True)
        self.snapshot.unlink(missing_ok=True)

    @contextlib.contextmanager
    def locked(self):
        """While the block runs, nobody else changes the image. Others wait here."""
        with open(self.lock, "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            yield

    def replace(self, new_disk, new_recipe):
        """VMs that are running keep the old disk: it exists until the last one has ended."""
        with self.locked():
            self.remove_snapshot()
            os.replace(new_disk, self.disk)
            os.replace(new_recipe, self.recipe)


def read_recipe(path):
    recipe = {"size": "8G", "memory": "4096", "cpus": "4"}
    for line in path.read_text().splitlines():
        line = line.split("#")[0].strip()
        if line:
            key, _, value = line.partition("=")
            recipe[key.strip()] = value.strip()
    if not re.fullmatch(r"\d+[MG]", recipe["size"]):
        die(f"{path}: size must be a number followed by M or G, such as 8G")
    if not recipe["memory"].isdigit():
        die(f"{path}: memory must be a number of MiB, such as 4096")
    if not recipe["cpus"].isdigit():
        die(f"{path}: cpus must be a number, such as 4")
    return recipe


def recipe_without_base(path, origin):
    """For a disk that this recipe does not lead to: only how much memory and how many CPUs."""
    text = re.sub(r"(?m)^\s*(base|id)\s*=.*\n?", "", path.read_text())
    return f"{origin}\n{text}"


def with_new_id(recipe):
    """Images with the same ID have the same content, because exporting and importing keeps it."""
    text = re.sub(r"(?m)^\s*id\s*=.*\n?", "", recipe).rstrip("\n")
    return f"{text}\nid = {secrets.token_hex(16)}\n"


# ---- Making snapshots


def current_key(image):
    return run(PROGRAMS / "fvm", "key", image.disk, stdout=subprocess.PIPE).stdout


def has_current_snapshot(image):
    if not image.key.exists() or not image.snapshot.exists():
        return False
    return image.key.read_bytes() == current_key(image)


def boot_and_save(image, work):
    """Boot the image. When its start script is done, the VM saves itself and ends.

    The agent comes first, and puts the current version of itself on the disk. The VM has a network
    card, but it leads nowhere: what was put on the disk without internet access must not get it.
    """
    programs = {
        "init": (PROGRAMS / "fvm-agent").read_bytes(),
        "start": (PROGRAMS / "image_init.sh").read_bytes(),
    }
    write_small_initramfs(work / "start.cpio", programs)
    recipe = read_recipe(image.recipe)
    resources = ["-m", recipe["memory"], "-p", recipe["cpus"]]
    files = ["-i", work / "start.cpio", "-d", image.disk, "-s", image.snapshot]
    # Linux hands words that it does not know on to the first program, here the agent.
    kernel_options = f"{KERNEL_OPTIONS} {NETWORK_KERNEL_OPTION} prepare-disk"
    ours, theirs = socket.socketpair()
    theirs.close()
    with ours:
        network = ["-n", f"fd:{ours.fileno()}"]
        run_vm(
            [*resources, "-x", "none", "-V", "none", *network, *files, "-a", kernel_options],
            keep_open=[ours.fileno()],
            time_limit=BOOT_TIME_LIMIT,
        )


def is_snapshot(path):
    if not path.exists():
        return False
    with open(path, "rb") as file:
        return file.read(6) == b"fastvm"


def copy_disk(disk, copy, *options):
    """Takes little time and space where the file system can share data between files."""
    run("cp", "--reflink=auto", "--sparse=always", *options, disk, copy)
    copy.chmod(0o600)


def make_snapshot(image, even_if_current=False):
    # Several VMs may be started at once and all find the snapshot out of date. The first one
    # makes it, and the others wait for the lock and then find it done.
    with image.locked():
        image.must_exist()
        if has_current_snapshot(image) and not even_if_current:
            return
        say(f"preparing {image.name} for {'this machine' if image.is_shared else 'its next start'}")
        with work_directory() as work:
            image.remove_snapshot()
            if image.is_shared:
                # A copy, because running VMs read from the old disk, and would see every change
                copy_disk(image.disk, work / "disk")
                os.replace(work / "disk", image.disk)
            boot_and_save(image, work)
        if image.is_shared:
            # From now on every VM relies on the disk being as it was when the snapshot was made.
            image.disk.chmod(0o400)
        if not is_snapshot(image.snapshot):
            die("taking the snapshot failed; the messages above may say why")
        # Only makes starts from a slow disk faster, so it does no harm if it fails.
        subprocess.run([PROGRAMS / "fvm", "record", image.snapshot], check=False)
        # The key must not outlive a power failure that the others do not: the VM would mix the
        # state of its file system in the snapshot with another one on the disk.
        persist(image.disk)
        persist(image.snapshot)
        image.key.write_bytes(current_key(image))


# ---- Building a disk


def base_files(recipe_directory):
    """What we add to the base image."""
    agent = (PROGRAMS / "fvm-agent").read_bytes()
    init = (PROGRAMS / "image_init.sh").read_bytes()
    files = {
        "init": (0o755, init),
        "fastvm/init": (0o755, init),
        "fastvm/agent": (0o755, agent),
    }
    warm_script = recipe_directory / "warm.sh"
    if warm_script.exists():
        files["fastvm/warm"] = (0o644, warm_script.read_bytes())
    return files


def unpack_base(disk, size, initramfs):
    run("truncate", "-s", size, disk)
    run("mke2fs", "-q", "-t", "ext4", "-F", disk)
    arguments = ["-m", "1024", "-i", initramfs, "-d", disk, "-a", KERNEL_OPTIONS + " fvm.unpack"]
    if run_vm(arguments, report="fvm-unpack") != "ok":
        die("unpacking the base image failed; is the size in the recipe large enough?")


def pack_recipe(directory, archive):
    """The whole directory, so that setup.sh can use the files next to it."""
    ownership = ["--owner=0", "--group=0"]
    run("tar", "-C", directory, "--exclude=./.fvm", *ownership, "-cf", archive, ".")
    say(f"copying {directory} into the VM, {archive.stat().st_size / 1e6:.1f} MB")


def run_setup(disk, recipe, archive):
    """The VM finds the archive on its second disk, without any file system."""
    say("running setup.sh")
    resources = ["-m", recipe["memory"], "-p", recipe["cpus"]]
    kernel_options = DISK_KERNEL_OPTIONS + " ip=dhcp fvm.setup"
    status = run_vm(
        [*resources, "-n", "user", "-d", disk, "-d", f"{archive},ro", "-a", kernel_options],
        report="fvm-setup",
    )
    if status is None:
        die("setup.sh failed: the VM ended before it was done")
    if status != "0":
        die(f"setup.sh failed with exit status {status}")
