# SPDX-License-Identifier: GPL-2.0-only
"""Checks of install.sh: other directories, moving, uninstalling, and keeping what is not ours."""

import os
import pathlib
import shutil
import subprocess

from harness import IMAGE, ROOT, check, expect, succeeded

COMPLETION_FILES = (
    "bash-completion/completions/fvm",
    "bash-completion/completions/ultravm",
    "zsh/site-functions/_fvm",
    "fish/vendor_completions.d/fvm.fish",
    "fish/vendor_completions.d/ultravm.fish",
)


def release_of(test):
    """An unpacked release with the programs under test, which may come from an installation."""
    release = test.scratch / "release"
    if release.exists():
        return release
    (release / "lib").mkdir(parents=True)
    for pattern in ("fastvm", "fvm", "fvm-agent", "fvm-image", "image_*", "vmlinux"):
        for program in test.programs.glob(pattern):
            shutil.copy(program, release / "lib")
    (release / "lib/VERSION").write_text(test.fvm("version").stdout)
    for name in ("LICENSE", "README.md", "release/install.sh"):
        shutil.copy(ROOT / name, release)
    for name in ("docs", "images"):
        shutil.copytree(ROOT / name, release / name)
    shutil.copytree(ROOT / "src/completion", release / "lib/completion")
    checksums = "find . -type f ! -name SHA256SUMS -exec sha256sum {} + > SHA256SUMS"
    subprocess.run(checksums, shell=True, cwd=release, check=True)
    return release


def install(test, *options, where=None, **environment):
    return subprocess.run(
        [release_of(test) / "install.sh", *options],
        cwd=where or test.scratch,
        env={**os.environ, **environment},
        capture_output=True,
        text=True,
    )


def files_below(directory):
    return sorted(str(path.relative_to(directory)) for path in directory.rglob("*"))


def runs_a_vm(fvm):
    done = subprocess.run([fvm, "run", IMAGE, "--", "echo", "works"], capture_output=True)
    expect(done.stdout, b"works\n", f"output of {fvm}")


@check("installing below a prefix, moving it, and uninstalling")
def check_installing_below_a_prefix(test):
    place = test.scratch / "with a space"
    place.mkdir()
    succeeded(install(test, "--prefix=one", where=place))  # relative to where the user is
    succeeded(install(test, "--prefix", place / "one"))  # again, over the first one
    before = files_below(place)
    succeeded(install(test, "--check", "--prefix=one", where=place))
    expect(files_below(place), before, "files after --check")
    runs_a_vm(place / "one/bin/fvm")
    (place / "one").rename(place / "two")
    runs_a_vm(place / "two/bin/fvm")
    for file in COMPLETION_FILES:
        expect((place / "two/share" / file).is_file(), True, f"whether {file} is there")
    (place / "two/bin/other").touch()
    succeeded(install(test, "--prefix=two", "--uninstall", where=place))
    expect(files_below(place), ["two", "two/bin", "two/bin/other", "two/lib", "two/share"])


@check("installing commands and programs into separate directories, for a package")
def check_installing_into_separate_directories(test):
    options = ["--prefix=/usr", "--libdir=/usr/libexec", "--bindir=/bin"]
    package = test.scratch / "package"
    previous = os.umask(0o077)  # others have to be able to use it even so
    try:
        succeeded(install(test, *options, DESTDIR=str(package)))
    finally:
        os.umask(previous)
    expect(sorted(os.listdir(package)), ["bin", "usr"])
    expect(os.readlink(package / "bin/fvm"), "../usr/libexec/fvm/fvm")
    expect((package / "usr/libexec/fvm/fastvm").stat().st_mode & 0o777, 0o755, "permissions")
    expect((package / "usr/libexec").stat().st_mode & 0o777, 0o755, "permissions")
    runs_a_vm(package / "bin/fvm")


@check("installing does not replace what belongs to others")
def check_installing_does_not_replace_what_belongs_to_others(test):
    for existing in ("bin/fvm", "lib/fvm/precious", "share/zsh/site-functions/_fvm"):
        prefix = test.scratch / existing.replace("/", "-")
        file = prefix / existing
        file.parent.mkdir(parents=True)
        file.write_text("mine")
        for options in ([], ["--uninstall"]):
            expect(install(test, f"--prefix={prefix}", *options).returncode, 1)
        expect(file.read_text(), "mine")
        expect([p for p in files_below(prefix) if pathlib.Path(prefix / p).is_file()], [existing])
    dangling = test.scratch / "dangling/bin/fvm"
    dangling.parent.mkdir(parents=True)
    dangling.symlink_to("/nowhere")
    expect(install(test, "--prefix=dangling").returncode, 1, "status with a link of others")
    expect(os.readlink(dangling), "/nowhere")
    for wrong in (["--prefix="], ["--libdir"], ["--perfix=/x"], ["--bindir=x", "--libdir=x"]):
        expect(install(test, *wrong).returncode, 1, f"status for {wrong}")
