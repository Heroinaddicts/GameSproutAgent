"""Offline integrity check shared by the Windows installer and the packaged skill."""
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import re
import stat


def _pins():
    # Same compile-time declaration as Shared/ReaRuntime.h. It is part of the
    # authenticated skill package, never read from the target runtime.
    result = {}
    with checked_file(Path(__file__).with_name("ReaRuntime.def")) as file:
        for line in file.read().decode("ascii").splitlines():
            fields = re.fullmatch(r'REA_PIN\(([A-Za-z0-9]+), "([A-Za-z0-9./+=_-]+)"\)', line)
            if not fields or fields[1] in result:
                raise ValueError("Invalid REA package declaration")
            result[fields[1]] = fields[2]
    return result


def _entry(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError(f"Unexpected link or reparse point: {path}")
    if not stat.S_ISDIR(info.st_mode) and (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1):
        raise ValueError(f"Expected an ordinary, unlinked file: {path}")
    return info


def check_directory(path: Path):
    if (os.name != "nt" or not path.is_absolute() or len(path.drive) != 2
            or any(part.endswith((" ", ".")) or ":" in part for part in path.parts[1:])):
        raise ValueError(f"Expected an absolute Windows drive path: {path}")
    for folder in (*reversed(path.parents), path):
        if not stat.S_ISDIR(_entry(folder).st_mode):
            raise ValueError(f"Expected a directory: {folder}")


@contextmanager
def checked_file(path: Path):
    before = _entry(path)
    if not stat.S_ISREG(before.st_mode):
        raise ValueError(f"Expected a regular file: {path}")
    with path.open("rb") as source:
        if not os.path.samestat(before, os.fstat(source.fileno())):
            raise ValueError(f"File replaced before reading: {path}")
        yield source
        after = _entry(path)
        if (not os.path.samestat(before, after) or before.st_size != after.st_size
                or before.st_mtime_ns != after.st_mtime_ns):
            raise ValueError(f"File changed while reading: {path}")


PINS = _pins()
TREE_SHA256 = PINS["BackendSha256"]
NODE_SHA256 = {"arm64": PINS["NodeArm64"], "x64": PINS["NodeX64"]}


def check_node(executable, arch):
    with checked_file(executable) as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != NODE_SHA256[arch]:
            raise ValueError(f"Unexpected Node executable for {arch}: {executable}")


def check_package(package):
    """Hash the complete pinned npm file tree, including bundled dependencies."""
    check_directory(package)
    tree = hashlib.sha256()

    def visit(folder):
        before = _entry(folder)
        for path in sorted(folder.iterdir(), key=lambda p: p.name):
            if stat.S_ISDIR(_entry(path).st_mode):
                visit(path)
            else:
                with checked_file(path) as stream:
                    tree.update(path.relative_to(package).as_posix().encode() + b"\0")
                    digest = hashlib.sha256()
                    for block in iter(lambda: stream.read(32 * 1024), b""):
                        digest.update(block)
                    tree.update(digest.digest())
        after = _entry(folder)
        if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
            raise ValueError(f"Package changed while verifying: {folder}")

    visit(package)
    if tree.hexdigest() != PINS["TreeSha256"]:
        raise ValueError(f"Unexpected REA package contents: {package}")


def verify_runtime(root: Path, arch: str):
    check_directory(root)
    node, package = root / PINS["WindowsNode"], root / PINS["PackagePath"]
    check_node(node, arch)
    check_package(package)
    return node, package


def _fingerprint(root):
    # Each record includes the type and case-sensitive UTF-8 path. Empty folders count.
    records = {}
    pending = [root]
    while pending:
        folder = pending.pop()
        before = _entry(folder)
        for child in folder.iterdir():
            if len(records) >= 7341:
                raise ValueError("Unexpected additional Windows backend entries")
            name = child.relative_to(root).as_posix().encode("utf-8")
            if stat.S_ISDIR(_entry(child).st_mode):
                records[name] = b"D" + name + b"\0"
                pending.append(child)
            else:
                with checked_file(child) as stream:
                    records[name] = b"F" + name + b"\0" + hashlib.file_digest(stream, "sha256").digest()
        after = _entry(folder)
        if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
            raise ValueError(f"Directory changed while verifying: {folder}")
    tree = hashlib.sha256()
    for name in sorted(records):
        tree.update(records[name])
    return tree.hexdigest()


def verify(root: Path) -> None:
    """Require the complete pinned runtime. Missing or unsafe installations raise ValueError."""
    try:
        check_directory(root)
        if _fingerprint(root) != TREE_SHA256:
            raise ValueError(f"Windows backend tree SHA-256 mismatch: {root}")
    except OSError as exc:
        raise ValueError(f"Cannot verify Windows backend: {exc}") from exc
