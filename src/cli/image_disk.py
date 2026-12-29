# SPDX-License-Identifier: GPL-2.0-only
"""Makes the disk of an image, and the snapshot of a VM that has booted from it."""

import contextlib
import ctypes
import fcntl
import os
import re
import shutil
import signal
import subprocess
import sys

from image_common import IMAGES, PROGRAMS, die, run, say, work_directory

KERNEL_OPTIONS = "console=ttyS0 quiet reboot=t panic=-1"
DISK_KERNEL_OPTIONS = KERNEL_OPTIONS + " root=/dev/vda rw init=/fastvm/init"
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


def run_vm(arguments, report=None):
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
        ) as vm,
        contextlib.ExitStack() as on_exit,
    ):
        on_exit.callback(vm.kill)  # if we are interrupted: Popen would wait for its end
        for raw_line in vm.stdout:
            line = raw_line.decode(errors="replace").rstrip()
            if report and line.startswith(report + ": "):
                result = line.removeprefix(report + ": ")
            elif not is_noise(line) and not line.startswith("fastvm: snapshot saved"):
                print("  " + line, file=sys.stderr)
        on_exit.pop_all()  # it has ended by itself
    if vm.returncode < 0:
        say(f"the VM was killed by signal {-vm.returncode}")
    elif vm.returncode > 0:
        say(f"the VM failed: fastvm ended with exit status {vm.returncode}")
    return result


# ---- Images and recipes


class Image:
    """The files of one image, see the top of this file."""

    def __init__(self, name):
        if not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,60}", name):
            die(f"{name!r} cannot be the name of an image: use letters, digits and _ . -")
        IMAGES.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.name = name
        self.disk = IMAGES / f"{name}.ext4"
        self.snapshot = IMAGES / f"{name}.snap"
        self.key = IMAGES / f"{name}.key"
        self.recipe = IMAGES / f"{name}.recipe"
        self.lock = IMAGES / f"{name}.lock"

    def must_exist(self):
        if not self.disk.exists():
            die(f"there is no image named {self.name} (to see all: fvm image ls)")

    def remove_snapshot(self):
        self.snapshot.unlink(missing_ok=True)
        self.key.unlink(missing_ok=True)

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


# ---- Making snapshots


def current_key(image):
    return run(PROGRAMS / "fvm", "key", image.disk, stdout=subprocess.PIPE).stdout


def has_current_snapshot(image):
    if not image.key.exists() or not image.snapshot.exists():
        return False
    return image.key.read_bytes() == current_key(image)


def install_agent(disk):
    """Put this build's agent on the disk, without mounting it, which would need root."""
    commands = f"""\
cd /fastvm
rm agent
write "{PROGRAMS}/fvm-agent" agent
set_inode_field agent mode 0100755
"""
    quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
    run("debugfs", "-w", "-f", "-", disk, input=commands.encode(), **quiet)
    # debugfs reports success even if a command has failed, for example because the disk is full.
    show = ["debugfs", "-R", "cat /fastvm/agent", disk]
    written = run(*show, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
    if written != (PROGRAMS / "fvm-agent").read_bytes():
        die(f"cannot write to {disk}; is it full? Build the image again with a larger size")


def boot_and_save(image):
    """Boot the image. When its init script is done, the VM saves itself and ends."""
    recipe = read_recipe(image.recipe)
    network, kernel_options = [], DISK_KERNEL_OPTIONS
    if shutil.which("passt"):
        network = ["-n", "user"]
        kernel_options += " ip=dhcp"
    else:
        say("passt is not installed, so these VMs will have no network card")
    resources = ["-m", recipe["memory"], "-p", recipe["cpus"]]
    files = ["-d", image.disk, "-s", image.snapshot]
    run_vm([*resources, "-x", "none", *network, *files, "-a", kernel_options])


def is_snapshot(path):
    if not path.exists():
        return False
    with open(path, "rb") as file:
        return file.read(6) == b"fastvm"


def copy_disk(disk, copy):
    """Takes little time and space where the file system can share data between files."""
    run("cp", "--reflink=auto", "--sparse=always", disk, copy)
    copy.chmod(0o600)


def renew_disk(image):
    """Replace the disk by a repaired copy with the current agent.

    It has to be a copy: running VMs read from the old one, and would see every change.
    """
    with work_directory() as work:
        copy = work / "disk"
        copy_disk(image.disk, copy)
        if not check_filesystem(copy):
            die(f"{image.disk} is damaged; build or import the image again")
        install_agent(copy)
        image.remove_snapshot()
        os.replace(copy, image.disk)


def make_snapshot(image, even_if_current=False):
    # Several VMs may be started at once and all find the snapshot out of date. The first one
    # makes it, and the others wait for the lock and then find it done.
    with image.locked():
        image.must_exist()
        if has_current_snapshot(image) and not even_if_current:
            return
        say(f"preparing {image.name} for this machine")
        renew_disk(image)
        boot_and_save(image)
        # From now on every VM relies on the disk being as it was when the snapshot was made.
        image.disk.chmod(0o400)
        if not is_snapshot(image.snapshot):
            die("taking the snapshot failed; the messages above may say why")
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
