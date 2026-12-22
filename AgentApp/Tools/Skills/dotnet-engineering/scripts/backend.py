"""Offline integrity check shared by the Windows installer and the packaged skill."""
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import stat


# Computed from the three pinned upstream distributions, not an installed manifest.
TREE_SHA256 = "b1192ea29b5c0cb112a5eea6ebb28c608a0eb3609e440979023e2e03e9b7bda8"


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
