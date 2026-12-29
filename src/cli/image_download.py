# SPDX-License-Identifier: GPL-2.0-only
"""Downloads a container image as the base of a disk, and packs it for the VM that unpacks it.

The first part speaks the protocol of container registries (OCI distribution). Everything it
downloads has to match a checksum from the recipe, or from a file that did. If the recipe only has a
tag, such as debian:12, we have to trust the registry to tell us the checksum for it."""

import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import tarfile
import urllib.error
import urllib.request

from image_common import DOWNLOAD_TIMEOUT, DOWNLOADS, die, run, sha256_of, work_directory

MANIFEST_TYPES = [
    "application/vnd.oci.image.index.v1+json",
    "application/vnd.docker.distribution.manifest.list.v2+json",
    "application/vnd.oci.image.manifest.v1+json",
    "application/vnd.docker.distribution.manifest.v2+json",
]
ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"


class DropTokenOnRedirect(urllib.request.HTTPRedirectHandler):
    """Registries redirect to storage servers of others, which must not see our access token."""

    def redirect_request(self, *arguments):
        request = super().redirect_request(*arguments)
        if request:
            request.headers.pop("Authorization", None)
            request.unredirected_hdrs.pop("Authorization", None)
        return request


def get_registry_token(opener, challenge, repository):
    """Get the token that public registries give to anybody who asks."""
    fields = dict(re.findall(r'(\w+)="([^"]*)"', challenge))
    if "realm" not in fields:
        die(f"the registry wants a login that fvm does not support: {challenge}")
    query = f"service={fields.get('service', '')}&scope=repository:{repository}:pull"
    with opener.open(f"{fields['realm']}?{query}", timeout=DOWNLOAD_TIMEOUT) as response:
        answer = json.load(response)
    return answer.get("token") or answer["access_token"]


def open_registry_url(url, repository):
    opener = urllib.request.build_opener(DropTokenOnRedirect)
    headers = {"Accept": ", ".join(MANIFEST_TYPES)}
    try:
        request = urllib.request.Request(url, headers=headers)
        return opener.open(request, timeout=DOWNLOAD_TIMEOUT)
    except urllib.error.HTTPError as error:
        if error.code != 401:
            raise
        challenge = error.headers.get("WWW-Authenticate", "")
    headers["Authorization"] = "Bearer " + get_registry_token(opener, challenge, repository)
    request = urllib.request.Request(url, headers=headers)
    return opener.open(request, timeout=DOWNLOAD_TIMEOUT)


def fetch(host, repository, kind, digest):
    """Download a file named by its checksum, or find it in the cache. Returns its path."""
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
        die(f"{host}/{repository}: unsupported checksum {digest!r}")
    cached = DOWNLOADS / digest.replace(":", "-")
    if cached.exists():
        return cached
    url = f"https://{host}/v2/{repository}/{kind}/{digest}"
    with work_directory() as work:
        partial = work / "download"
        try:
            with open_registry_url(url, repository) as response, open(partial, "wb") as file:
                shutil.copyfileobj(response, file)
        except urllib.error.HTTPError as error:
            explain_failure(error, host.replace("registry-1.docker.io", "docker.io"), repository)
            raise
        if "sha256:" + sha256_of(partial) != digest:
            die(f"{url}: wrong checksum")
        os.replace(partial, cached)
    return cached


def find_platform_manifest(index):
    for entry in index["manifests"]:
        platform = entry.get("platform", {})
        if platform.get("os") == "linux" and platform.get("architecture") == "amd64":
            return entry["digest"]
    die("the base image does not exist for Linux on x86-64 (amd64)")


def parse_reference(reference):
    """Split the name of an image like docker does. Returns host, repository, tag and checksum."""
    name, _, digest = reference.partition("@")
    host, _, rest = name.partition("/")
    if not rest or not ("." in host or ":" in host):
        host, rest = "docker.io", name
    repository, _, tag = rest.partition(":")
    if host == "docker.io" and "/" not in repository:
        repository = f"library/{repository}"
    if (
        not re.fullmatch(r"[a-z0-9]+([._/-]+[a-z0-9]+)*", repository)
        or not re.fullmatch(r"[\w.-]*", tag)
        or not re.fullmatch(r"(sha256:[0-9a-f]{64})?", digest)
    ):
        die(f"base must look like debian:12 or debian@sha256:..., not {reference!r}")
    return host, repository, tag or "latest", digest


def api_host(host):
    return "registry-1.docker.io" if host == "docker.io" else host


def explain_failure(error, host, repository):
    """Ends with a message, unless the error means that there is no such image."""
    if error.code == 429 and host == "docker.io":
        mirror = f"mirror.gcr.io/{repository}"
        die(f"docker.io allows only few downloads per hour. Try later, or use base = {mirror}")
    if error.code not in (401, 403, 404):
        raise error


def pin(reference):
    """The same image, named by its checksum."""
    host, repository, tag, digest = parse_reference(reference)
    if not digest:
        url = f"https://{api_host(host)}/v2/{repository}/manifests/{tag}"
        try:
            with open_registry_url(url, repository) as response:
                digest = "sha256:" + hashlib.sha256(response.read()).hexdigest()
        except urllib.error.HTTPError as error:
            explain_failure(error, host, repository)
            die(f"{host} has no public image {repository} with the tag {tag}")
    return f"{host}/{repository}@{digest}"


def fetch_layers(reference):
    """Download an image. Returns the archives that it consists of, the lowest layer first."""
    host, repository, _, digest = parse_reference(reference)
    host = api_host(host)
    manifest = json.loads(fetch(host, repository, "manifests", digest).read_bytes())
    if "manifests" in manifest:
        digest = find_platform_manifest(manifest)
        manifest = json.loads(fetch(host, repository, "manifests", digest).read_bytes())
    return [fetch(host, repository, "blobs", layer["digest"]) for layer in manifest["layers"]]


# ---- Packing the base image into an initramfs
#
# The kernel unpacks an initramfs as root. That way the files keep their owners and permissions,
# although nothing on this machine runs as root.


def open_layer(path):
    with open(path, "rb") as file:
        is_zstd = file.read(4) == ZSTD_MAGIC
    if is_zstd:
        data = run("zstd", "-dcq", path, stdout=subprocess.PIPE).stdout
        return tarfile.open(fileobj=io.BytesIO(data))
    return tarfile.open(path)


def remove_below(tree, directory):
    for path in list(tree):
        if path.startswith(directory + "/"):
            del tree[path]


def apply_layer(tree, layer):
    """Add the files of a layer to the tree, which maps paths to (archive, entry).

    A file named .wh.NAME deletes NAME from the layers below, and .wh..wh..opq deletes
    everything in its directory.
    """
    added = {}
    for entry in layer:
        path = os.path.normpath("/" + entry.name).lstrip("/")
        directory, name = os.path.split(path)
        if name == ".wh..wh..opq":
            remove_below(tree, directory)
        elif name.startswith(".wh."):
            deleted = os.path.join(directory, name.removeprefix(".wh."))
            tree.pop(deleted, None)
            remove_below(tree, deleted)
        elif path:
            added[path] = (layer, entry)
    tree.update(added)


class CpioWriter:
    """Writes the archive format of an initramfs ("newc")."""

    DIRECTORY = 0o040000
    FILE = 0o100000
    SYMLINK = 0o120000
    CHARACTER_DEVICE = 0o020000
    BLOCK_DEVICE = 0o060000

    def __init__(self, file):
        self.file = file
        self.count = 0

    def add(self, path, mode, data=b"", owner=(0, 0), mtime=0, device=(0, 0)):
        self.count += 1
        name = path.encode() + b"\0"
        links = 1
        fields = [self.count, mode, *owner, links, mtime, len(data), 0, 0, *device, len(name), 0]
        header = b"070701" + b"".join(b"%08X" % field for field in fields)
        self.write_padded(header + name)
        self.write_padded(data)

    def write_padded(self, data):
        self.file.write(data + b"\0" * (-len(data) % 4))

    def add_tar_entry(self, path, archive, entry):
        permissions = entry.mode & 0o7777
        common = {"owner": (entry.uid, entry.gid), "mtime": int(entry.mtime)}
        device = (entry.devmajor, entry.devminor)
        if entry.isdir():
            self.add(path, self.DIRECTORY | permissions, **common)
        elif entry.issym():
            self.add(path, self.SYMLINK | 0o777, entry.linkname.encode(), **common)
        elif entry.isfile() or entry.islnk():
            data = archive.extractfile(entry).read()
            self.add(path, self.FILE | permissions, data, **common)
        elif entry.ischr():
            self.add(path, self.CHARACTER_DEVICE | permissions, device=device, **common)
        elif entry.isblk():
            self.add(path, self.BLOCK_DEVICE | permissions, device=device, **common)

    def finish(self):
        self.add("TRAILER!!!", 0)


def write_small_initramfs(output, programs):
    """programs maps names to content."""
    with open(output, "wb") as file:
        cpio = CpioWriter(file)
        for name, content in programs.items():
            cpio.add(name, cpio.FILE | 0o755, content)
        cpio.finish()


def write_initramfs(output, layer_paths, extra_files):
    """extra_files maps paths to (permissions, content)."""
    tree = {}
    for layer_path in layer_paths:
        apply_layer(tree, open_layer(layer_path))
    with open(output, "wb") as file:
        cpio = CpioWriter(file)
        for path in sorted(tree):
            cpio.add_tar_entry(path, *tree[path])
        cpio.add("fastvm", cpio.DIRECTORY | 0o755)
        for path, (permissions, content) in extra_files.items():
            cpio.add(path, cpio.FILE | permissions, content)
        cpio.finish()
