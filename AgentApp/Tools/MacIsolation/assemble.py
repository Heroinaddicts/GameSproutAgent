"""Build the arm64 guest without extracting a Linux root into a macOS directory."""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import subprocess
import tarfile
import tempfile


HERE = Path(__file__).resolve().parent
MODULES = HERE.parents[1] / "Modules"
LOCK = json.loads((HERE / "guest.lock.json").read_bytes())
VF = LOCK["vfkit"]["sha256"]
KERNEL = LOCK["kernel"]["sha256"]
ROOT = LOCK["rootfs"]["sha256"]


def digest(file):
    h = hashlib.sha256()
    with file.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def verify(path, expected):
    if not path.is_file() or path.resolve() != path or digest(path) != expected:
        raise ValueError(f"Unverified guest component: {path.name}")


def archive(root, output, supervisor, limits):
    """Write Linux newc records. Neither follow nor materialize symlinks on the host."""
    with tarfile.open(root, "r:") as source, output.open("xb") as raw, \
            gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0, compresslevel=1) as stream:
        items = {}
        serial = 0

        def emit(name, mode, size=0, payload=b"", device=(0, 0)):
            nonlocal serial
            serial += 1
            key = name.encode() + b"\0"
            fields = (serial, mode, 0, 0, 1, 0, size, 0, 0, *device, len(key), 0)
            if size > 0xffffffff or len(key) > 4096:
                raise ValueError(f"Oversize initramfs record: {name}")
            stream.write(b"070701" + b"".join(f"{n:08x}".encode() for n in fields) + key)
            stream.write(b"\0" * (-(110 + len(key)) % 4))
            if isinstance(payload, bytes):
                stream.write(payload)
            else:
                shutil.copyfileobj(payload, stream, 1024 * 1024)
            stream.write(b"\0" * (-size % 4))

        for item in source:
            name = PurePosixPath(item.name)
            if (name.is_absolute() or ".." in name.parts or not name.parts or str(name) != item.name
                    or name in items or not (item.isdir() or item.isreg() or item.issym())
                    or name.parts[0] in ("init", "agent", "exchange", "TRAILER!!!")):
                raise ValueError(f"Unexpected root entry: {name}")
            if item.issym():
                target = PurePosixPath(item.linkname)
                if target.is_absolute() or os.path.normpath(str(name.parent / target)).split("/")[0] == "..":
                    raise ValueError(f"Link escapes guest: {name}")
            items[name] = item
        for name, item in sorted(items.items(), key=lambda pair: (len(pair[0].parts), pair[0])):
            if len(name.parts) > 1 and (name.parent not in items or not items[name.parent].isdir()):
                raise ValueError(f"Invalid guest parent: {name}")
            if item.isdir():
                emit(str(name), stat.S_IFDIR | (item.mode & 0o1777))
            elif item.issym():
                link = item.linkname.encode()
                emit(str(name), stat.S_IFLNK | 0o777, len(link), link)
            else:
                with source.extractfile(item) as data:
                    emit(str(name), stat.S_IFREG | (item.mode & 0o777), item.size, data)
        emit("dev/console", stat.S_IFCHR | 0o600, device=(5, 1))
        emit("exchange", stat.S_IFDIR | 0o700)
        emit("agent", stat.S_IFDIR | 0o700)
        for name, data in (("init", (HERE / "init").read_bytes()),
                           ("agent/runner.py", (HERE / "runner.py").read_bytes()),
                           ("agent/supervisor.py", supervisor), ("agent/DocumentLimits.def", limits)):
            emit(name, stat.S_IFREG | (0o755 if name == "init" else 0o600), len(data), data)
        emit("TRAILER!!!", 0)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--header", type=Path, required=True)
    args = parser.parse_args()
    if not all(p.is_absolute() for p in (args.source, args.output, args.header)):
        parser.error("Absolute guest input and output directories are required")
    vfkit = args.source / "guest-deps/vfkit"
    kernel = args.source / "guest-deps/vmlinux-arm64"
    root = args.source / "guest-root/rootfs.tar"
    verify(root, ROOT)
    verify(vfkit, VF)
    verify(kernel, KERNEL)
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", vfkit], check=True)
    args.output.mkdir(exist_ok=True, parents=True)
    args.header.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as folder:
        tmp = Path(folder)
        shutil.copyfile(vfkit, tmp / "vfkit")
        (tmp / "vfkit").chmod(0o755)
        shutil.copyfile(kernel, tmp / "Image")
        verify(tmp / "vfkit", VF)
        verify(tmp / "Image", KERNEL)
        image = tmp / "initramfs.gz"
        supervisor = (MODULES / "ToolRunModule/isolated_exec.py").read_bytes()
        limits = (MODULES / "Shared/DocumentLimits.def").read_bytes()
        archive(root, image, supervisor, limits)
        verify(root, ROOT)
        header = (f'#define VM_VFKIT_SHA "{VF}"\n#define VM_KERNEL_SHA "{KERNEL}"\n'
                  f'#define VM_INITRD_SHA "{digest(image)}"\n'
                  f'#define VM_SUPERVISOR_SHA "{hashlib.sha256(supervisor).hexdigest()}"\n'
                  f'#define VM_LIMITS_SHA "{hashlib.sha256(limits).hexdigest()}"\n')
        for name in ("Image", "initramfs.gz", "vfkit"):
            (tmp / name).replace(args.output / name)
        with tempfile.NamedTemporaryFile(dir=args.header.parent, delete=False) as stream:
            stream.write(header.encode())
        Path(stream.name).replace(args.header)


if __name__ == "__main__":
    main()
