"""Windows REA package verification and admission for isolated engineering tools."""
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import hashlib
import os
from pathlib import Path
import re
import stat
import sys
import threading
import time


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


_SLOTS = "Local\\GameSprout.AgentApp.Rea.v1."


class _MemoryStatus(ctypes.Structure):
    _fields_ = [("length", wintypes.DWORD), ("load", wintypes.DWORD),
                ("total", ctypes.c_uint64), ("available", ctypes.c_uint64),
                ("totalPageFile", ctypes.c_uint64), ("availablePageFile", ctypes.c_uint64),
                ("totalVirtual", ctypes.c_uint64), ("availableVirtual", ctypes.c_uint64),
                ("availableExtended", ctypes.c_uint64)]


class _BasicLimits(ctypes.Structure):
    _fields_ = [("time_limits", ctypes.c_int64 * 2), ("flags", wintypes.DWORD),
                ("working_set", ctypes.c_size_t * 2), ("active_processes", wintypes.DWORD),
                ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD),
                ("scheduling", wintypes.DWORD)]


class _JobLimits(ctypes.Structure):
    _fields_ = [("basic", _BasicLimits), ("io", ctypes.c_uint64 * 6),
                ("memory", ctypes.c_size_t * 4)]


def _kernel():
    kernel = ctypes.WinDLL("kernel32.dll", use_last_error=True, winmode=0x800)  # System32
    kernel.GetActiveProcessorCount.argtypes = (wintypes.WORD,)
    kernel.GetActiveProcessorCount.restype = wintypes.DWORD
    kernel.GlobalMemoryStatusEx.argtypes = (ctypes.POINTER(_MemoryStatus),)
    kernel.GlobalMemoryStatusEx.restype = wintypes.BOOL
    kernel.CreateEventW.argtypes = (ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR)
    kernel.CreateEventW.restype = wintypes.HANDLE
    kernel.CreateJobObjectW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR)
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    kernel.SetInformationJobObject.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    kernel.SetInformationJobObject.restype = wintypes.BOOL
    kernel.GetCurrentProcess.argtypes = ()
    kernel.GetCurrentProcess.restype = wintypes.HANDLE
    kernel.AssignProcessToJobObject.argtypes = (wintypes.HANDLE, wintypes.HANDLE)
    kernel.AssignProcessToJobObject.restype = wintypes.BOOL
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    kernel.CloseHandle.restype = wintypes.BOOL
    return kernel


def _capacity(kernel):
    cpu = kernel.GetActiveProcessorCount(0xffff)  # ALL_PROCESSOR_GROUPS
    memory = _MemoryStatus(length=ctypes.sizeof(_MemoryStatus))
    if not cpu or not kernel.GlobalMemoryStatusEx(ctypes.byref(memory)) or not memory.total:
        raise OSError("Cannot determine available REA execution capacity")
    # Match AgentReaService. Re-read available physical memory on every pass.
    capacity = max(1, min(8, cpu // 2, (memory.total >> 20) // 2048))
    return min(capacity, max(0, ((memory.available >> 20) - 512) // 768))


def _release(kernel, handle):
    if not kernel.CloseHandle(handle):
        raise ctypes.WinError(ctypes.get_last_error())


def _contain_script(kernel):
    # A single isolated skill process may import this file multiple times via
    # runpy. Join once, before spawning, so even the first child starts in the
    # job. The unnamed, non-inheritable handle must live until process exit.
    with vars(sys).setdefault("_agentapp_rea_job_lock", threading.Lock()):
        if hasattr(sys, "_agentapp_rea_job"):
            return
        job = kernel.CreateJobObjectW(None, None)
        if not job:
            raise ctypes.WinError(ctypes.get_last_error())
        limits = _JobLimits()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if (not kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits))
                or not kernel.AssignProcessToJobObject(job, kernel.GetCurrentProcess())):
            error = ctypes.get_last_error()
            _release(kernel, job)
            raise ctypes.WinError(error)
        sys._agentapp_rea_job = job


def _claim(kernel, name, *, shared=False):
    # Only the wait marker is shared. Never signal an event or inherit it
    # into the backend. Only creation of a new slot confers ownership.
    ctypes.set_last_error(0)
    handle = kernel.CreateEventW(None, True, False, name)
    error = ctypes.get_last_error()
    if not handle:
        raise ctypes.WinError(error)
    if error and not (shared and error == 183):  # ERROR_ALREADY_EXISTS
        _release(kernel, handle)
        if error == 183:
            return None
        raise ctypes.WinError(error)
    return handle


@contextmanager
def rea_lease(seconds):
    """Share the service's Windows admission limit without any project grant."""
    deadline = time.monotonic() + seconds

    def remaining():
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("REA execution budget exhausted")
        return left

    kernel = _kernel()
    start = os.getpid()
    waiting = handle = None
    try:
        try:
            while not handle:
                remaining()
                count = _capacity(kernel)
                for i in range(count):
                    handle = _claim(kernel, _SLOTS + str((start + i) % count))
                    if handle:
                        break
                if not handle:
                    if not waiting:
                        waiting = _claim(kernel, _SLOTS + "wait", shared=True)
                    start += 1
                    time.sleep(min(remaining(), 0.05))
        finally:
            if waiting:
                _release(kernel, waiting)
        _contain_script(kernel)
        remaining()
        yield remaining
    finally:
        if handle:
            _release(kernel, handle)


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
