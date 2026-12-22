"""Use only the Windows tool selection in the launcher's authenticated skill package."""
import ctypes
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import sysconfig


def system_root():
    buffer = ctypes.create_unicode_buffer(32768)
    if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(buffer, len(buffer)) < len(buffer):
        raise OSError("Windows system directory unavailable")
    return Path(buffer.value).parent


def digest(path):
    if not path.is_absolute() or len(path.drive) != 2 or path.resolve(strict=True) != path:
        raise ValueError("Expected a direct local tool path")
    before = path.lstat()
    if not stat.S_ISREG(before.st_mode) or before.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("Redirected tool")
    with path.open("rb") as stream:
        if not os.path.samestat(before, os.fstat(stream.fileno())):
            raise ValueError("Tool replaced before verification")
        value = hashlib.file_digest(stream, "sha256").hexdigest()
    after = path.lstat()
    if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
        raise ValueError("Tool changed during verification")
    return value


def tree_digest(root):
    """Same canonical ordering as the engineering package's install_tree."""
    if not root.is_absolute() or len(root.drive) != 2 or root.resolve(strict=True) != root:
        raise ValueError("Expected a direct local tool directory")
    files = {}
    pending = [root]
    while pending:
        folder = pending.pop()
        before = folder.lstat()
        if before.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError("Redirected tool directory")
        # Windows directory enumeration already supplies attributes and file
        # types. Never resolve each SDK file through the entire directory chain.
        with os.scandir(folder) as entries:
            for entry in entries:
                info = entry.stat(follow_symlinks=False)
                if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                    raise ValueError("Redirected tool dependency")
                path = Path(entry.path)
                if stat.S_ISDIR(info.st_mode):
                    pending.append(path)
                elif stat.S_ISREG(info.st_mode):
                    with path.open("rb") as stream:
                        file = os.fstat(stream.fileno())
                        if (file.st_nlink != 1 or file.st_size != info.st_size
                                or file.st_mtime_ns != info.st_mtime_ns):
                            raise ValueError("Changed or linked tool dependency")
                        files[path.relative_to(root).as_posix()] = hashlib.file_digest(stream, "sha256").digest()
                else:
                    raise ValueError("Invalid tool entry")
        after = folder.lstat()
        if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
            raise ValueError("Tool directory changed during verification")
    result = hashlib.sha256()
    for name in sorted(files):
        result.update(name.encode() + b"\0" + files[name])
    return result.hexdigest()


def selected(*names):
    root = Path(__file__).absolute().parents[2]
    manifest = root / "manifest.json"
    if root.name != "AgentSkills" or manifest.resolve(strict=True) != manifest:
        raise ValueError("Run the installed skill from AgentSkills")
    record = json.loads(manifest.read_bytes())["toolchain"]
    return verify(record, names)


def verify(record, names):
    if record["arch"] != {"win-arm64": "arm64", "win-amd64": "x64"}[sysconfig.get_platform()]:
        raise ValueError("Unexpected skill architecture")
    files = record["files"]
    result = {}
    for name in {"python", *names}:
        entry = files[name]
        path = Path(entry["path"])
        if digest(path) != entry["sha256"] or (name == "python" and path != Path(sys.executable)):
            raise ValueError(f"Changed {name}. Run Setup.ps1 to verify the toolchain")
        result[name] = path
    for group in record["groups"]:
        if result.keys() & set(group["members"]):
            if tree_digest(Path(group["path"])) != group["sha256"]:
                raise ValueError("Changed tool dependencies. Run Setup.ps1")
    return result
