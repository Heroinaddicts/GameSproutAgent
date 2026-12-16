"""Run a project command, work order or read-only export in a private Linux namespace.

Invoked by the trusted host, including via WSL. Exports never open ticket state.
Work orders require the handoff module's private ticket layout. Optional public Go module archives can be provisioned
in <AgentAppData>/public-go-proxy following the standard GOPROXY file layout.
"""

import argparse
from contextlib import contextmanager, ExitStack
import ctypes
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import secrets
import select
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time


UID = 65534
SAFE_PATH = "/usr/local/go/bin:/usr/bin:/bin"
PRIVATE = Path("/var/tmp/gamesprout-agent-isolation-v1")
TOOL_DIRS = ("bin", "lib", "lib64", "libexec", "include", "share", "local/go")
EXPORT_LIMIT = 8 * 1024 * 1024


def require(ok, message):
    if not ok:
        raise ValueError(message)


def relative(value):
    p = Path(value)
    require(not p.is_absolute() and ".." not in p.parts, "invalid workspace-relative path")
    return p


def exact_dir(path):
    require(path.is_absolute() and path.resolve(strict=True) == path and path.is_dir(),
            "expected an existing directory without links: " + str(path))
    return path


def ticket(args):
    workspace = exact_dir(Path(args.workspace))
    parent = workspace.parent
    live = bool(args.live_view)
    if live:
        require(parent == Path(__file__).resolve().parent, "expected a private verification view")
        parent = exact_dir(Path(args.live_view))
    require(workspace.name == "workspace" and parent.parent.name == "tickets"
            and parent.parent.parent.parent.name == "workspaces", "private ticket workspace required")
    manifest = parent / "identity.json"
    require(manifest.is_file() and not manifest.is_symlink(), "missing ticket identity")
    identity = json.loads(manifest.read_bytes())
    require(bool(identity.get("projectRoot")) == live, "workspace mode mismatch")
    number = str(identity["number"])
    project = identity["projectId"]
    require(identity.get("version") == 1 and identity.get("actorId") and number.isdecimal()
            and int(number) > 0 and parent.name == number and (not args.ticket or args.ticket == number)
            and (not args.build_owner or args.build_owner == identity["actorId"])
            and parent.parent.parent.name == hashlib.sha256(project.encode()).hexdigest(),
            "ticket identity does not match the isolated workspace")
    scopes = {relative(s) for s in identity["writableDirectories"]}
    require(scopes and scopes == {relative(s) for s in args.writable}, "ticket write scope mismatch")
    scopes = sorted((s for s in scopes if not any(p in scopes for p in s.parents)), key=str)
    for s in [*scopes, relative(args.cwd)]:
        exact_dir(workspace / s)
    stamp = manifest.stat()
    generation = identity.get("workspaceId") or (str(stamp.st_ino) + ":" + str(stamp.st_ctime_ns))
    key = [str(parent if live else workspace), project, identity["actorId"], number, generation]
    return workspace, scopes, hashlib.sha256(json.dumps(key).encode()).hexdigest(), parent.parents[3]


def portable(name):
    stem = name.split(".")[0].upper()
    return (name.casefold() != ".git" and not any(ord(c) < 32 or c in '<>:"/\\|?*' for c in name)
            and name.rstrip(". ") == name and stem not in {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
            and not re.fullmatch(r"(COM|LPT)[1-9¹²³]", stem))


def inventory(root, *, hash_files=True):
    """Select ordinary files/directories and reject ambiguous aliases."""
    result = {}
    def visit(directory):
        seen = set()
        for path in directory.iterdir():
            name = path.name.casefold()
            require(portable(path.name) and name not in seen, "unsupported or ambiguous file name: " + str(path))
            seen.add(name)
            info = path.lstat()
            key = path.relative_to(root)
            if stat.S_ISDIR(info.st_mode):
                result[key] = None
                visit(path)
            else:
                require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1,
                        "links and special files cannot be published: " + str(key))
                if not hash_files:
                    # A disposable shell mirror needs only the manifest, not a
                    # second read of every source file before copying it.
                    result[key] = b""
                    continue
                with path.open("rb") as source:
                    digest = hashlib.sha256()
                    for block in iter(lambda: source.read(1024 * 1024), b""):
                        digest.update(block)
                result[key] = digest.digest()
    visit(exact_dir(root))
    return result


def make_owner_tree(source, destination, entries):
    destination.mkdir()
    os.chown(destination, UID, UID)
    for name, digest in entries.items():
        target = destination / name
        if digest is None:
            target.mkdir()
        else:
            shutil.copyfile(source / name, target)
            target.chmod(0o755 if (source / name).stat().st_mode & 0o111 else 0o644)
        os.chown(target, UID, UID)


def public_modules(workspace, output, profile):
    output.mkdir()
    if not profile:
        return
    proxy = profile / "public-go-proxy"
    if not proxy.exists():
        return
    exact_dir(proxy)
    archives = set()
    for sums in workspace.rglob("go.sum"):
        if sums.resolve(strict=True) != sums or not sums.is_file():
            continue
        for line in sums.read_text(encoding="utf-8").splitlines():
            fields = line.split()
            if len(fields) != 3 or not fields[2].startswith("h1:"):
                continue
            mod, version = fields[0], fields[1].removesuffix("/go.mod")
            if not re.fullmatch(r"[A-Za-z0-9._~/-]+", mod) or not re.fullmatch(r"v[0-9][A-Za-z0-9.+-]*", version):
                continue
            if any(not part or part.startswith(".") for part in mod.split("/")):
                continue
            escape = lambda text: re.sub("[A-Z]", lambda m: "!" + m[0].lower(), text)
            archives.add(Path(escape(mod), "@v", escape(version)))
    for archive in archives:
        for suffix in (".zip", ".info", ".mod"):
            name = Path(str(archive) + suffix)
            src = proxy / name
            if src.is_file() and src.resolve(strict=True) == src:
                dest = output / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(src, dest)


libc = ctypes.CDLL(None, use_errno=True)


def checked(result, operation):
    if result != 0:
        err = ctypes.get_errno()
        raise OSError(err, operation + ": " + os.strerror(err))


def mount(source, target, kind=None, flags=0, data=None):
    def arg(value):
        return os.fsencode(value) if value is not None else None
    checked(libc.mount(arg(source), arg(target), arg(kind), ctypes.c_ulong(flags), arg(data)), "mount " + str(target))


def bind(source, target, readonly, device=False):
    if Path(source).is_dir():
        target.mkdir(parents=True, exist_ok=True)
    elif not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        target.touch()
    mount(source, target, flags=4096)  # MS_BIND; nested host mounts are excluded.
    mount(None, target, flags=4096 | 32 | 2 | (0 if device else 4) | (1 if readonly else 0))


def restrict_kernel():
    # Filesystem Unix sockets can cross a network namespace. Only anonymous,
    # process-local socketpairs are needed; disable external transports and io_uring.
    sc = ctypes.CDLL("libseccomp.so.2", use_errno=True)
    sc.seccomp_init.restype = ctypes.c_void_p
    ctx = ctypes.c_void_p(sc.seccomp_init(0x7fff0000))  # SCMP_ACT_ALLOW
    require(ctx.value, "seccomp_init failed")
    class Compare(ctypes.Structure):
        _fields_ = [("arg", ctypes.c_uint), ("op", ctypes.c_uint),
                    ("a", ctypes.c_uint64), ("b", ctypes.c_uint64)]
    sc.seccomp_rule_add_array.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int,
                                          ctypes.c_uint, ctypes.POINTER(Compare)]
    try:
        for name in (b"socket", b"socketpair", b"io_uring_setup", b"setns", b"unshare", b"ptrace",
                     b"bpf", b"keyctl", b"add_key", b"request_key", b"perf_event_open"):
            nr = sc.seccomp_syscall_resolve_name(name)
            require(nr >= 0, "cannot resolve syscall " + name.decode())
            compare = Compare(0, 1, socket.AF_UNIX, 0) if name == b"socketpair" else None  # SCMP_CMP_NE
            require(sc.seccomp_rule_add_array(ctx, 0x50000 | errno.EPERM, nr, int(compare is not None),
                                               ctypes.byref(compare) if compare is not None else None) == 0,
                    "cannot install syscall rule")
        checked(libc.prctl(38, 1, 0, 0, 0), "no_new_privs")
        require(sc.seccomp_load(ctx) == 0, "cannot enable seccomp")
    finally:
        sc.seccomp_release(ctx)


def run_tests(command, env):
    """Run as the unprivileged guest. A zero exit with no passing test is inconclusive."""
    go = command[0] == "go"
    passed = False
    with subprocess.Popen(command, env=env, stdout=subprocess.PIPE) as process:
        for line in process.stdout:
            if go:
                try:
                    event = json.loads(line)
                except ValueError:
                    sys.stdout.buffer.write(line)
                    continue
                if event.get("Action") == "pass" and event.get("Test"):
                    passed = True
                if "Output" in event:
                    sys.stdout.buffer.write(event["Output"].encode())
            else:
                sys.stdout.buffer.write(line)
                # CTest also exits zero if every registered test was skipped or disabled.
                if re.match(rb"\s*\d+/\d+\s+Test\s+#\d+: .*\sPassed\s+[\d.]+ sec\s*$", line):
                    passed = True
        code = process.wait()
    if code:
        return code if code >= 0 else 128 - code
    if not passed:
        print("No passing test cases (empty or skipped suite).", file=sys.stderr)
        return 1
    return 0


def inner(config):
    data = json.loads(config.read_bytes())
    jail = Path(data["jail"])
    # Build the filesystem from explicit toolchain paths; no host /mnt, /run,
    # /root, sockets, user profiles, Windows executables, WSL init, or sysfs.
    for part in TOOL_DIRS:
        source = Path("/usr") / part
        if source.is_dir():
            bind(source, jail / "usr" / part, True)
    for part in ("bin", "lib", "lib64"):
        if (jail / "usr" / part).exists():
            (jail / part).symlink_to("usr/" + part)
    (jail / "etc").mkdir()
    (jail / "etc/passwd").write_text("agent:x:65534:65534:Agent:/tmp:/bin/sh\n")
    (jail / "etc/group").write_text("agent:x:65534:\n")
    for name in ("null", "zero", "random", "urandom"):
        bind(Path("/dev") / name, jail / "dev" / name, False, device=True)
    for name, path in (("fd", "/proc/self/fd"), ("stdin", "/proc/self/fd/0"), ("stdout", "/proc/self/fd/1"),
                       ("stderr", "/proc/self/fd/2"), ("shm", "/tmp")):
        (jail / "dev" / name).symlink_to(path)
    (jail / "proc").mkdir()
    mount("proc", jail / "proc", "proc", flags=1 | 2 | 4 | 8)
    if data.get("export"):
        # This mount disappears with the namespace. No home, mirror or cache is shared.
        (jail / "tmp").mkdir()
        mount("tmpfs", jail / "tmp", "tmpfs", flags=2 | 4,
              data=f"size=128m,nr_inodes=16384,uid={UID},gid={UID},mode=0700")
    else:
        bind(data["modules"], jail / "public-go-proxy", True)
        bind(data["temp"], jail / "tmp", False)
        for plugin in data.get("plugins", []):
            bind(plugin, jail / "tmp" / Path(plugin).name, True)
    bind(data["workspace"], jail / "workspace", True)
    if not data.get("export"):
        for scope, mirror in data["mirrors"].items():
            bind(mirror, jail / "workspace" / scope, False)
    if data["test"]:
        require(not data["mirrors"] and not data["plugins"], "tests cannot use writable source mirrors or plugins")
        # Only the trusted launcher can open this fresh, private file. Close
        # both copies before running any project code, including CMake setup.
        proof = (config.parent / "test-mount").open("xb")
    cap_end = int(Path("/proc/sys/kernel/cap_last_cap").read_text())
    for cap in range(cap_end + 1):
        checked(libc.prctl(24, cap, 0, 0, 0), "drop capability")
    os.chroot(jail)
    os.chdir("/workspace/" + data["cwd"])
    # Keep a trusted PID 1. Dropping UID/GID clears Linux's parent-death
    # signal; only the workload child changes credentials. Killing unshare
    # therefore always kills PID 1 and tears down the whole PID namespace.
    child = os.fork()
    if child:
        if data["test"]:
            proof.close()
        _, status = os.waitpid(child, 0)
        code = os.waitstatus_to_exitcode(status)
        os._exit(code if code >= 0 else 128 - code)
    os.setgroups([])
    os.setgid(UID)
    os.setuid(UID)
    restrict_kernel()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    resource.setrlimit(resource.RLIMIT_FSIZE, (512 << 20, 512 << 20))
    resource.setrlimit(resource.RLIMIT_NOFILE, (1024, 1024))
    resource.setrlimit(resource.RLIMIT_NPROC, (256, 256))
    os.umask(0o022)
    if data.get("probe"):
        # Check the fixed guest PATH after mounts, privilege drop and kernel
        # restrictions. No user program or project file participates.
        require(os.access("/bin/sh", os.X_OK), "missing isolated shell")
        try:
            cmake_builder()
            cmake = bool(shutil.which("cmake", path=SAFE_PATH))
        except ValueError:
            cmake = False
        print(json.dumps(dict(isolation=True, go=bool(shutil.which("go", path=SAFE_PATH)),
                              cmake=cmake, ctest=bool(shutil.which("ctest", path=SAFE_PATH)))), flush=True)
        return
    env = dict(PATH=SAFE_PATH, HOME="/tmp", TMPDIR="/tmp", TMP="/tmp", TEMP="/tmp",
               AGENTAPP_SCRATCH="/tmp", XDG_CACHE_HOME="/tmp/.cache", LANG="C.UTF-8", SHELL="/bin/sh",
               GOCACHE="/tmp/go-cache", GOPATH="/tmp/go", GOTOOLCHAIN="local",
               GOPROXY="file:///public-go-proxy", GOSUMDB="off", GOTELEMETRY="off", GOMAXPROCS="4")
    if data["test"]:
        with proof:
            require(os.statvfs("/workspace").f_flag & os.ST_RDONLY, "read-only test mount not available")
            proof.write(b"ro")
        if data["prepare"]:
            status = subprocess.run(data["prepare"], env=env).returncode
            if status:
                sys.exit(status if status >= 0 else 128 - status)
        sys.exit(run_tests(data["command"], env))
    os.execvpe(data["command"][0], data["command"], env)


def private_dir(path):
    path.mkdir(mode=0o700, exist_ok=True)
    exact_dir(path)
    st = path.stat()
    require(st.st_uid == 0 and st.st_mode & 0o077 == 0, "unsafe private state directory")


@contextmanager
def directory_lock(path, *, wait):
    descriptor = os.open(path, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | (0 if wait else fcntl.LOCK_NB))
        yield
    finally:
        os.close(descriptor)


def allocate_stage(locks):
    """Recover abandoned launches only under our root-owned, non-guest scratch parent."""
    private_dir(PRIVATE)
    scratch = PRIVATE / "commands"
    private_dir(scratch)
    # Serialize allocation/recovery, not execution. A separate lease lasts until
    # all child processes have stopped and this command has removed its files.
    with directory_lock(scratch, wait=True):
        for directory in scratch.iterdir():
            if not re.fullmatch("run-[a-f0-9]{32}", directory.name):
                continue
            try:
                info = directory.lstat()
                if not stat.S_ISDIR(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o077:
                    continue
                with directory_lock(directory, wait=False):
                    shutil.rmtree(directory)
            except (BlockingIOError, FileNotFoundError):
                continue
        stage = scratch / ("run-" + secrets.token_hex(16))
        stage.mkdir(mode=0o700)
        locks.enter_context(directory_lock(stage, wait=False))
        locks.callback(shutil.rmtree, stage)
        return stage


def candidate_version(root, *, input_files=None):
    manifest = [(p.as_posix(), digest.hex() if digest is not None else None)
                for p, digest in sorted(inventory(root).items())]
    if input_files is not None:
        # Keep the exact input bytes' digests alongside the private build receipt.
        # Both fresh and cached successes must refer to this same inventory.
        input_files.update((path, digest) for path, digest in manifest if digest is not None)
    return hashlib.sha256(json.dumps(manifest, separators=(",", ":")).encode()).hexdigest()


def cmake_builder():
    # Keep Unix Makefiles where available. Only consider programs in the
    # guest's fixed toolchain path, never Windows or the launching shell's PATH.
    for generator, programs in (("Unix Makefiles", ("gmake", "make", "smake")),
                                ("Ninja", ("ninja-build", "ninja", "samu"))):
        for program in programs:
            path = shutil.which(program, path=SAFE_PATH)
            if path:
                return generator, path
    raise ValueError("CMake requires make or Ninja in the isolated environment")


def build_key(args, work_key, workspace, modules, version, builder):
    """A success witness concerns one specific supervisor, runtime and ticket revision."""
    if not args.build_revision or args.build_revision < 1 or not args.build_call or not args.build_owner:
        return None
    try:
        # The guest can read these toolchain directories, but can never modify them.
        # ctime and inode also change for a replacement with preserved size and mtime.
        roots = [str(Path("/usr") / part) for part in TOOL_DIRS if (Path("/usr") / part).is_dir()]
        files = subprocess.run(["/usr/bin/find", "-H", *roots, "-xdev", "-printf", r"%p\0%D:%i:%m:%s:%C@\0"],
                               capture_output=True, check=True, timeout=10)
        imports = workspace.parent / "imports.json"
        ingredients = [work_key, args.build_revision, args.build_system, args.build_mode or "default", builder,
                       str(relative(args.cwd)), version,
                       candidate_version(modules), hashlib.sha256(imports.read_bytes()).hexdigest() if imports.exists() else None,
                       hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                       hashlib.sha256(files.stdout).hexdigest(), Path("/proc/sys/kernel/random/boot_id").read_text().strip()]
        # Contents alone omit executable bits and the timestamps visible to build scripts.
        for file in sorted(workspace.rglob("*")):
            info = file.stat()
            ingredients.append((file.relative_to(workspace).as_posix(), info.st_mode, info.st_mtime_ns))
        return hashlib.sha256(json.dumps(ingredients).encode()).hexdigest()
    except (OSError, ValueError, subprocess.SubprocessError):
        return None  # Missing evidence disables reuse; the normal build can still run.


def emit_build(receipt):
    with Path(__file__).with_name("build-result.json").open("x", encoding="utf-8") as output:
        json.dump(receipt, output)


def launch_namespace(descriptor, *, capture=False):
    runner = ["/usr/bin/unshare", "--mount", "--propagation", "private", "--net", "--uts", "--ipc",
              "--pid", "--fork", "--kill-child=KILL", "/usr/bin/python3", "-I", str(Path(__file__).resolve()),
              "--inner", str(descriptor)]
    owner = os.getpid()
    def follow_owner():
        checked(libc.prctl(1, signal.SIGKILL, 0, 0, 0), "parent death signal")
        if os.getppid() != owner:
            os._exit(125)
    return subprocess.Popen(runner, stdin=subprocess.DEVNULL, close_fds=True, preexec_fn=follow_owner,
                            stdout=subprocess.PIPE if capture else None)


class ExportFailure(Exception):
    def __init__(self, code, status=125):
        self.code = code
        self.status = status


def require_shell_command(command):
    # The trusted host stages the exact same contract as the C++ validator
    # beside this file, outside the guest's disposable workspace.
    source = Path(__file__).resolve().with_name("DocumentLimits.def")
    require(source.is_file() and not source.is_symlink(), "missing host command limits")
    limits = {}
    for line in source.read_text("ascii").splitlines():
        field = re.fullmatch(r"DOCUMENT_LIMIT\(([A-Za-z]+), *([1-9][0-9]{0,8})\)", line)
        require(field and field[1] not in limits, "invalid host command limits")
        limits[field[1]] = int(field[2])
    require(len(command) == 4 and command[:3] == ["--", "/bin/sh", "-c"] and command[3].strip()
            and "\0" not in command[3] and len(command[3].encode("utf-16-le")) <= 2 * limits["CommandUnits"],
            "expected one bounded shell command")


def run_export(args):
    require(not (args.ticket is not None or args.live_view or args.writable or args.command_receipt
                 or args.build_system or args.build_mode or args.build_fresh or args.build_revision is not None
                 or args.build_call is not None or args.build_owner is not None) and args.cwd == ".",
            "export cannot use a ticket, writable scope or build")
    require_shell_command(args.command)
    workspace = exact_dir(Path(args.workspace))
    require(workspace.name == "workspace" and workspace.parent == Path(__file__).resolve().parent,
            "expected a private export view beside the host supervisor")
    try:
        output = capture_export(args, workspace)
        result = dict(kind="export", exit_code=0, bytes=len(output), sha256=hashlib.sha256(output).hexdigest())
    except ExportFailure as failure:
        result = dict(kind="export", exit_code=failure.status, code=failure.code)
    if args.export_receipt:
        # Only the outer supervisor can reach this file. Neither stream can supply a status.
        with Path(__file__).with_name("export-result.json").open("x", encoding="utf-8") as receipt:
            json.dump(result, receipt)
    if result["exit_code"]:
        return result["exit_code"]
    sys.stdout.buffer.write(output)
    sys.stdout.buffer.flush()
    return 0


def capture_export(args, workspace, *, probe=False):
    owner = select.poll()
    if args.watch_stdin:
        owner.register(0, select.POLLIN | select.POLLHUP | select.POLLERR)
    deadline = time.monotonic() + args.timeout
    def check_owner():
        if args.watch_stdin and owner.poll(0):
            raise ExportFailure("CANCELLED")
        if time.monotonic() >= deadline:
            raise ExportFailure("TIMEOUT")
    output = bytearray()
    with ExitStack() as locks:
        stage = Path(locks.enter_context(tempfile.TemporaryDirectory(dir="/var/tmp"))) if probe else allocate_stage(locks)
        jail = stage / "root"
        jail.mkdir(mode=0o755)
        descriptor = stage / "config.json"
        descriptor.write_text(json.dumps(dict(export=True, probe=probe, jail=str(jail), workspace=str(workspace),
                                              cwd=".", command=args.command[1:], test=False)))
        check_owner()
        process = launch_namespace(descriptor, capture=True)
        try:
            readable = select.poll()
            readable.register(process.stdout, select.POLLIN | select.POLLHUP | select.POLLERR)
            with process.stdout:
                while True:
                    check_owner()
                    if not readable.poll(40):
                        continue
                    chunk = os.read(process.stdout.fileno(), 65536)
                    if not chunk:
                        break
                    if len(output) + len(chunk) > EXPORT_LIMIT:
                        raise ExportFailure("OUTPUT_LIMIT")
                    output.extend(chunk)
            while process.poll() is None:
                check_owner()
                time.sleep(0.04)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        check_owner()
        if process.returncode:
            raise ExportFailure("COMMAND_FAILED", process.returncode if process.returncode >= 0 else 128 - process.returncode)
    if not output:
        raise ExportFailure("EMPTY_OUTPUT")
    check_owner()
    return output


def run(args):
    require(os.geteuid() == 0, "a trusted Linux namespace launcher with mount privileges is required")
    build = args.build_system
    require(args.build_mode is None or build == "go" or (build == "cmake" and args.build_mode == "test"),
            "unsupported mode for this build system")
    require(not args.build_fresh or build, "fresh requires a build")
    mode = args.build_mode or "default"
    child = args.child_test is not None
    if child:
        require(args.verification_only and re.fullmatch("[a-f0-9]{64}", args.child_test) and args.test_scope
                and not args.writable and args.ticket is None and args.live_view is None and args.build_revision is None,
                "invalid temporary test binding")
    else:
        require(not args.test_scope, "unexpected test scope")
    if args.verification_only:
        require(build in ("go", "cmake") and mode == "test" and args.build_owner and args.build_call
                and (child or (args.live_view and args.ticket and (args.build_revision or 0) > 0))
                and not (args.project or args.export or args.command or args.command_receipt),
                "verification requires a bound test on a private source copy")
    require(1 <= args.timeout <= 600 and (not args.command if build else args.command[:1] == ["--"] and len(args.command) > 1),
            "expected a bounded timeout and -- followed by a program")
    if args.export:
        require(not args.project, "choose one isolated command mode")
        return run_export(args)
    require(not args.export_receipt, "unexpected export receipt")
    if child:
        workspace = exact_dir(Path(args.workspace))
        require(workspace.name == "workspace" and workspace.parent == Path(__file__).resolve().parent,
                "expected a private temporary test copy")
        scopes = [relative(s) for s in args.test_scope]
        target = relative(args.cwd)
        require(any(target.is_relative_to(scope) for scope in scopes), "test target outside assigned roots")
        for directory in [*scopes, target]:
            exact_dir(workspace / directory)
        work_key, profile = None, None
    elif args.project:
        require(not (args.ticket is not None or args.live_view or args.writable or build or args.build_revision is not None
                     or args.build_call is not None or args.build_owner is not None), "project command cannot use a ticket")
        require_shell_command(args.command)
        workspace = exact_dir(Path(args.workspace))
        require(workspace.name == "workspace" and workspace.parent == Path(__file__).resolve().parent,
                "expected a private project view beside the host supervisor")
        exact_dir(workspace / relative(args.cwd))
        scopes, work_key, profile = [Path(".")], None, None
    else:
        require(args.writable, "expected ticket write scopes")
        workspace, scopes, work_key, profile = ticket(args)
    if build:
        # An absent toolchain cannot produce a build or test result, even on a cache hit.
        tools = ("go",) if build == "go" else (("cmake", "ctest") if mode == "test" else ("cmake",))
        for tool in tools:
            require(shutil.which(tool, path=SAFE_PATH), "tool unavailable in the isolated environment: " + tool)
    builder = cmake_builder() if build == "cmake" else None
    watch = select.poll()
    if args.watch_stdin:
        watch.register(0, select.POLLIN | select.POLLHUP | select.POLLERR)
    with ExitStack() as locks:
        stage = allocate_stage(locks)
        # Only ticket build evidence outlives a command. Neither the guest's home
        # nor its writable project mirror is ever used as a publication source.
        state = stage
        if work_key:
            state = PRIVATE / work_key
            private_dir(state)
            locks.enter_context(directory_lock(state, wait=False))
        local_tmp = stage / "tmp"
        local_tmp.mkdir(mode=0o700)
        os.chown(local_tmp, UID, UID)
        mirrors = {}
        modules = stage / "modules"
        public_modules(workspace, modules, profile)
        witness = state / "last-success.json"
        products = state / "plugins"
        plugins = []
        prepare = None
        if build:
            # Only the supervisor can write the companion receipt beside Qt's temporary script.
            # Build output and project-controlled stdout are deliberately kept separate from it.
            inputs = {}
            version = candidate_version(workspace, input_files=inputs)
            key = None if mode == "test" else build_key(args, work_key, workspace, modules, version, builder)
            evidence = dict(kind="build", system=build, mode=mode, cwd=args.cwd, candidate_version=version,
                            input_files=inputs)
            if child:
                require(inputs and all(any(Path(name).is_relative_to(scope) for scope in scopes) for name in inputs),
                        "temporary test input outside assigned roots")
                evidence["child_test"] = args.child_test
            if key and not args.build_fresh and witness.is_file():
                try:
                    previous = json.loads(witness.read_bytes())
                except (OSError, ValueError):
                    previous = {}
                if isinstance(previous, dict) and previous.get("key") == key and previous.get("original_call_id"):
                    require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
                    emit_build(dict(evidence, ok=True, exit_code=0, reused=True, evidence_kind="prior_success",
                                    original_call_id=previous["original_call_id"]))
                    return 0
            output = Path(tempfile.mkdtemp(prefix="build-", dir=local_tmp))
            os.chown(output, UID, UID)
            artifacts = "/tmp/" + output.name
            if build == "go" and mode == "test":
                command = ["go", "test", "-mod=readonly", "-count=1", "-json", "."]
            elif build == "go":
                flags = ["-buildmode=plugin"] if mode == "plugin" else []
                filename = "plugin.so" if mode == "plugin" else "output"
                command = ["go", "build", "-mod=readonly", *flags, "-o", artifacts + "/" + filename, "."]
            else:
                command = ["/bin/sh", "-ec",
                           'cmake -S . -B "$1" -G "$2" "-DCMAKE_MAKE_PROGRAM:FILEPATH=$3" -DCMAKE_BUILD_TYPE=Debug'
                           ' && cmake --build "$1" --config Debug', "cmake-build", artifacts, *builder]
                if mode == "test":
                    prepare = command
                    command = ["ctest", "--test-dir", artifacts, "-C", "Debug", "--no-tests=error", "--output-on-failure"]
        else:
            command = args.command[1:]
            for i, s in enumerate(scopes):
                mirrors[s] = stage / ("scope-" + str(i))
                make_owner_tree(workspace / s, mirrors[s], inventory(workspace / s, hash_files=False))
            if products.exists():
                private_dir(products)
                plugins = [str(exact_dir(p)) for p in products.glob("build-*")]
        # Do not let an earlier witness stand in for an interrupted execution.
        witness.unlink(missing_ok=True)
        jail = stage / "root"
        jail.mkdir(mode=0o755)
        descriptor = stage / "config.json"
        descriptor.write_text(json.dumps(dict(jail=str(jail), workspace=str(workspace), modules=str(modules), plugins=plugins,
                                              mirrors={str(s):str(p) for s,p in mirrors.items()}, temp=str(local_tmp),
                                              cwd=str(relative(args.cwd)), command=command, test=mode == "test", prepare=prepare)))
        require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
        # If Windows/Qt disappears, the independent guest timeout and owner
        # pipe stop the namespace init and all descendants (including daemons).
        process = launch_namespace(descriptor)
        deadline = time.monotonic() + args.timeout
        try:
            while process.poll() is None:
                require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
                require(time.monotonic() < deadline, "isolated command timed out")
                time.sleep(0.04)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
        code = process.returncode if process.returncode >= 0 else 128 - process.returncode
        if build:
            if mode == "test":
                require((stage / "test-mount").read_bytes() == b"ro", "missing read-only test mount proof")
                evidence["source_read_only"] = True
            require(candidate_version(workspace) == version, "candidate changed during build")
            if mode == "plugin" and code == 0:
                plugin = exact_dir(output) / "plugin.so"
                info = plugin.lstat()
                require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_size > 0,
                        "no ordinary Go plugin produced in the ticket artifact directory")
                # This verified artifact is part of the build receipt. Archive
                # just the plugin, never its sibling files or the build cache.
                private_dir(products)
                artifact = stage / "completed-plugin"
                artifact.mkdir(mode=0o755)
                shutil.copyfile(plugin, artifact / "plugin.so")
                (artifact / "plugin.so").chmod(0o444)
                os.rename(artifact, products / output.name)
                evidence["artifact_path"] = artifacts + "/plugin.so"
            emit_build(dict(evidence, ok=code == 0, exit_code=code, artifact_dir=artifacts,
                            reused=False, original_call_id=args.build_call, evidence_kind="executed"))
            if code == 0 and key and key == build_key(args, work_key, workspace, modules, version, builder):
                # stage and state share a filesystem and only root can write either.
                saved = stage / "success.json"
                saved.write_text(json.dumps(dict(key=key, original_call_id=args.build_call)), encoding="utf-8")
                os.replace(saved, witness)
        elif args.command_receipt:
            # Only the outer supervisor can reach Qt's per-invocation staging directory.
            with Path(__file__).with_name("command-result.json").open("x", encoding="utf-8") as receipt:
                json.dump(dict(exit_code=code, workspaceChanged=False), receipt)
        return code


if __name__ == "__main__":
    try:
        if sys.argv[1:] == ["--probe"]:
            require(os.geteuid() == 0, "missing namespace launcher privileges")
            with tempfile.TemporaryDirectory(dir="/var/tmp") as empty:
                os.chmod(empty, 0o755)
                args = argparse.Namespace(watch_stdin=False, timeout=10, command=[])
                sys.stdout.buffer.write(capture_export(args, Path(empty), probe=True))
        elif sys.argv[1:2] == ["--inner"]:
            inner(Path(sys.argv[2]))
        else:
            parser = argparse.ArgumentParser(description=__doc__)
            parser.add_argument("--workspace", required=True)
            parser.add_argument("--live-view", metavar="TICKET_DIRECTORY")
            parser.add_argument("--verification-only", action="store_true")
            parser.add_argument("--child-test", metavar="EXECUTION_SHA256")
            parser.add_argument("--test-scope", action="append")
            parser.add_argument("--project", action="store_true")
            parser.add_argument("--export", action="store_true")
            parser.add_argument("--export-receipt", action="store_true")
            parser.add_argument("--writable", action="append")
            parser.add_argument("--cwd", default=".")
            parser.add_argument("--ticket")
            parser.add_argument("--watch-stdin", action="store_true")
            parser.add_argument("--command-receipt", action="store_true")
            parser.add_argument("--timeout", type=int, default=120)
            parser.add_argument("--build-system", choices=("go", "cmake"))
            parser.add_argument("--build-mode", choices=("default", "plugin", "test"))
            parser.add_argument("--build-fresh", action="store_true")
            parser.add_argument("--build-revision", type=int)
            parser.add_argument("--build-call")
            parser.add_argument("--build-owner")
            parser.add_argument("command", nargs=argparse.REMAINDER)
            sys.exit(run(parser.parse_args()))
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        print("AgentApp isolation: " + str(exc), file=sys.stderr)
        sys.exit(125)
