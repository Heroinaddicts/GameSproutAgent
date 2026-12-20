"""Explicit, pinned provisioning of the three offline macOS guest inputs."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import posixpath
import shutil
import subprocess
import tarfile
import tempfile
from urllib.parse import urlsplit


LOCK = json.loads(Path(__file__).with_name("guest.lock.json").read_bytes())
EPOCH = 1795251600
DEFAULTS = {
    "usr/share/base-passwd/passwd.master": "etc/passwd",
    "usr/share/base-passwd/group.master": "etc/group",
    "usr/share/libc-bin/nsswitch.conf": "etc/nsswitch.conf",
}
ALIASES = {
    "usr/sbin/rmt": "rmt-tar",
    "etc/localtime": "../usr/share/zoneinfo/Etc/UTC",
    "usr/bin/cc": "gcc",
    "usr/bin/c++": "g++",
    "usr/bin/awk": "gawk",
    "usr/bin/pidof": "busybox",
    "usr/bin/go": "../local/go/bin/go",
    "usr/bin/gofmt": "../local/go/bin/gofmt",
    "usr/sbin/reboot": "../bin/busybox",
    "usr/sbin/halt": "../bin/busybox",
    "usr/sbin/poweroff": "../bin/busybox",
    "usr/sbin/mdev": "../bin/busybox",
    "etc/mtab": "../proc/self/mounts",
}


def directory(path):
    if not path.is_absolute() or path.resolve() != path:
        raise ValueError(f"Expected an absolute directory without links: {path}")
    path.mkdir(exist_ok=True, parents=True)
    return path


def verify(path, entry):
    if not path.is_file() or path.resolve() != path or path.stat().st_size != entry["size"]:
        raise ValueError(f"Missing or invalid file: {path}")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    if digest.hexdigest() != entry["sha256"]:
        raise ValueError(f"SHA-256 mismatch: {path}")


def obtain(cache, entry, download):
    url = entry["url"]
    parsed = urlsplit(url)
    name = posixpath.basename(parsed.path)
    if parsed.scheme != "https" or not name or name in (".", ".."):
        raise ValueError(f"Invalid locked URL: {url}")
    path = cache / name
    if not os.path.lexists(path) and download:
        directory(cache)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            part = Path(tmp) / name
            subprocess.run(["/usr/bin/curl", "--disable", "--fail", "--location", "--proto", "=https",
                            "--proto-redir", "=https", "--retry", "2", "--silent", "--show-error",
                            "--max-filesize", str(entry["size"]), "--output", part, url], check=True)
            verify(part, entry)
            part.replace(path)
    verify(path, entry)
    return path


def kernel(archive, target):
    expected = LOCK["kernel"]
    # Read only the locked regular file. Do not unpack links from the Kata tree.
    with tarfile.open(archive, "r|xz") as source:
        for item in source:
            if item.name == expected["member"] and item.isreg() and item.size == expected["size"]:
                with source.extractfile(item) as data, target.open("xb") as dest:
                    shutil.copyfileobj(data, dest)
                return
    raise ValueError("Missing arm64 kernel in locked archive")


def header(name, kind, mode, link=""):
    info = tarfile.TarInfo(name)
    info.uname = info.gname = "root"
    info.mtime = EPOCH
    info.type, info.mode, info.linkname = kind, mode, link
    return info


def rootfs(packages, go, output):
    """Stream ordered Linux members as GNU tar. No extraction or maintainer scripts."""
    seen = {}
    defaults = {}

    def add(info, data=None):
        if info.name in seen:
            if info.isdir() and seen[info.name] == tarfile.DIRTYPE:
                return
            raise ValueError(f"Duplicate guest entry: {info.name}")
        seen[info.name] = info.type
        target.addfile(info, data)

    def ingest(source, golang=False):
        for item in source:
            if not item.name or item.name in (".", "./"):
                continue
            if item.name.startswith("/") or ".." in item.name.split("/"):
                raise ValueError(f"Invalid guest path: {item.name}")
            name = posixpath.normpath(item.name)
            if golang:
                if name != "go" and not name.startswith("go/"):
                    raise ValueError(f"Unexpected Go archive path: {name}")
                name = "usr/local/" + name
                item.uid = item.gid = 0
                item.uname = item.gname = "root"
            item.name = name
            item.mode = 0o1777 if name in ("tmp", "var/tmp") else item.mode & ~0o6000
            parent = posixpath.dirname(name)
            if parent and seen.get(parent) != tarfile.DIRTYPE:
                raise ValueError(f"Missing guest directory: {parent}")
            if item.islnk():
                if name != "usr/bin/perl5.40.1" or item.linkname != "./usr/bin/perl":
                    raise ValueError(f"Unknown guest hard link: {name}")
                data = defaults["usr/bin/perl"][1]
                item.type, item.linkname, item.size = tarfile.REGTYPE, "", len(data)
                add(item, io.BytesIO(data))
            elif item.issym():
                if item.linkname.startswith("/"):
                    item.linkname = posixpath.relpath(item.linkname, "/" + parent)
                if posixpath.normpath(posixpath.join(parent, item.linkname)).split("/")[0] == "..":
                    raise ValueError(f"Guest link escapes tree: {name}")
                add(item)
            elif item.isdir():
                add(item)
            elif item.isreg():
                with source.extractfile(item) as data:
                    if name in DEFAULTS or name == "usr/bin/perl":
                        defaults[name] = item.mtime, data.read()
                        add(item, io.BytesIO(defaults[name][1]))
                    else:
                        add(item, data)
            else:
                raise ValueError(f"Special file in guest inputs: {name}")

    with tarfile.open(output, "x", format=tarfile.GNU_FORMAT) as target:
        for package in packages:
            payload = subprocess.run(["/usr/bin/tar", "-xOf", package, "data.tar.xz"],
                                     check=True, stdout=subprocess.PIPE).stdout
            with tarfile.open(fileobj=io.BytesIO(payload), mode="r|xz") as source:
                ingest(source)
        for name in ("usr/local", "usr/local/go"):
            add(header(name, tarfile.DIRTYPE, 0o755))
        with tarfile.open(go, "r|gz") as source:
            ingest(source, golang=True)
        for name in ("tmp", "dev", "dev/shm", "dev/pts", "sys", "proc", "run", "etc", "mnt", "root", "usr/sbin"):
            mode = 0o1777 if name in ("tmp", "dev/shm") else 0o700 if name == "root" else 0o755
            add(header(name, tarfile.DIRTYPE, mode))
        for name, link in ALIASES.items():
            if name not in seen:
                add(header(name, tarfile.SYMTYPE, 0o777, link))
        for original, name in DEFAULTS.items():
            info = header(name, tarfile.REGTYPE, 0o644)
            info.mtime, data = defaults[original]
            info.size = len(data)
            add(info, io.BytesIO(data))
    if len(seen) != LOCK["rootfs"]["entries"]:
        raise ValueError(f"Unexpected guest member count: {len(seen)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, required=True, help="Absolute archive cache directory")
    parser.add_argument("--output", type=Path, required=True, help="Absolute AGENTAPP_MAC_GUEST_ROOT")
    parser.add_argument("--download", action="store_true", help="Fetch missing pinned archives over HTTPS")
    args = parser.parse_args()
    cache = directory(args.cache)
    output = directory(args.output)
    binaries = directory(output / "guest-deps")
    root = directory(output / "guest-root")
    targets = {"vfkit": binaries / "vfkit", "kernel": binaries / "vmlinux-arm64", "rootfs": root / "rootfs.tar"}
    # A failed build or a stale input never replaces a frozen component.
    for key, path in targets.items():
        if os.path.lexists(path):
            verify(path, LOCK[key])
    with tempfile.TemporaryDirectory(dir=output) as work:
        staging = Path(work)
        deps = cache / "guest-deps"
        packages = cache / "guest-root"
        if not targets["vfkit"].exists():
            shutil.copyfile(obtain(deps, LOCK["vfkit"], args.download), staging / "vfkit")
            (staging / "vfkit").chmod(0o755)
        if not targets["rootfs"].exists():
            debs = [obtain(packages / "debs", entry, args.download) for entry in LOCK["packages"]]
            go = obtain(packages, LOCK["go"], args.download)
            rootfs(debs, go, staging / "rootfs.tar")
            verify(staging / "rootfs.tar", LOCK["rootfs"])
        if not targets["kernel"].exists():
            kernel(obtain(deps, LOCK["kata"], args.download), staging / "vmlinux-arm64")
        for key, path in targets.items():
            source = path if path.exists() else staging / path.name
            verify(source, LOCK[key])
            if key == "vfkit":
                subprocess.run(["/usr/bin/codesign", "--verify", "--strict", source], check=True)
        for key, path in targets.items():
            if not path.exists():
                (staging / path.name).replace(path)
            print(path.name, LOCK[key]["sha256"])


if __name__ == "__main__":
    main()
