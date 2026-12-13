"""Run an AgentApp work order in a private Linux mount/PID/network namespace.

Invoked by the trusted host, including via WSL. Only the handoff module's private
ticket layout is accepted. Optional public Go module archives can be provisioned
in <AgentAppData>/public-go-proxy following the standard GOPROXY file layout.
"""

import argparse
import ctypes
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import resource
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
    live = getattr(args, "live_view", False)
    if live:
        require(parent.name.startswith("verify-"), "expected a host-created verification view")
        parent = parent.parent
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
    return workspace, scopes, hashlib.sha256(json.dumps(key).encode()).hexdigest()


def portable(name):
    stem = name.split(".")[0].upper()
    return (name.casefold() != ".git" and not any(ord(c) < 32 or c in '<>:"/\\|?*' for c in name)
            and name.rstrip(". ") == name and stem not in {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
            and not re.fullmatch(r"(COM|LPT)[1-9¹²³]", stem))


def inventory(root):
    """Only export ordinary files/directories; reject aliases before touching the host."""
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


def publish(workspace, mirrors, originals):
    # Validate every scope and detect concurrent changes before exporting any of them.
    after = {s: inventory(m) for s, m in mirrors.items()}
    for s, original in originals.items():
        require(inventory(workspace / s) == original, "workspace changed during isolated execution")
    for s, original in originals.items():
        root = workspace / s
        current = after[s]
        # A file/directory conversion must remove the previous type first.
        gone = [p for p in original if p not in current or (original[p] is None) != (current[p] is None)]
        for p in sorted(gone, key=lambda n: len(n.parts), reverse=True):
            if original[p] is None:
                (root / p).rmdir()
            else:
                (root / p).unlink()
        for p, digest in current.items():
            dest = root / p
            if digest is None:
                dest.mkdir(exist_ok=True)
            elif original.get(p) != digest:
                with tempfile.NamedTemporaryFile(dir=dest.parent, prefix=".agentapp-write-", delete=False) as staged:
                    tmp = Path(staged.name)
                try:
                    shutil.copyfile(mirrors[s] / p, tmp)
                    shutil.copymode(mirrors[s] / p, tmp)
                    os.replace(tmp, dest)
                finally:
                    tmp.unlink(missing_ok=True)
    return after != originals


def public_modules(workspace, output, profile=None):
    output.mkdir()
    proxy = (profile or workspace.parents[4]) / "public-go-proxy"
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
    bind(data["modules"], jail / "public-go-proxy", True)
    bind(data["temp"], jail / "tmp", False)
    bind(data["workspace"], jail / "workspace", True)
    for scope, mirror in data["mirrors"].items():
        bind(mirror, jail / "workspace" / scope, False)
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
    env = dict(PATH=SAFE_PATH, HOME="/tmp", TMPDIR="/tmp", LANG="C.UTF-8", SHELL="/bin/sh",
               GOCACHE="/tmp/go-cache", GOPATH="/tmp/go", GOTOOLCHAIN="local",
               GOPROXY="file:///public-go-proxy", GOSUMDB="off", GOTELEMETRY="off", GOMAXPROCS="4")
    if data["test"]:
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


def candidate_version(root, *, input_files=None):
    manifest = [(p.as_posix(), digest.hex() if digest is not None else None)
                for p, digest in sorted(inventory(root).items())]
    if input_files is not None:
        # Keep the exact input bytes' digests alongside the private build receipt.
        # Both fresh and cached successes must refer to this same inventory.
        input_files.update((path, digest) for path, digest in manifest if digest is not None)
    return hashlib.sha256(json.dumps(manifest, separators=(",", ":")).encode()).hexdigest()


def build_key(args, work_key, workspace, modules, version):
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
        ingredients = [work_key, args.build_revision, args.build_system, args.build_mode or "default", str(relative(args.cwd)), version,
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


def run(args):
    require(os.geteuid() == 0, "a trusted Linux namespace launcher with mount privileges is required")
    build = args.build_system
    require(args.build_mode is None or build == "go" or (build == "cmake" and args.build_mode == "test"),
            "unsupported mode for this build system")
    require(not args.build_fresh or build, "fresh requires a build")
    mode = args.build_mode or "default"
    require(1 <= args.timeout <= 600 and (not args.command if build else args.command[:1] == ["--"] and len(args.command) > 1),
            "expected a bounded timeout and -- followed by a program")
    workspace, scopes, work_key = ticket(args)
    if mode == "test":
        # Missing infrastructure is not a failed test or a reproduced project defect.
        for tool in (("go",) if build == "go" else ("cmake", "ctest")):
            require(shutil.which(tool, path=SAFE_PATH), "test tool unavailable in the isolated environment: " + tool)
    private_dir(PRIVATE)
    state = PRIVATE / work_key
    private_dir(state)
    watch = select.poll()
    if args.watch_stdin:
        watch.register(0, select.POLLIN | select.POLLHUP | select.POLLERR)
    with (state / "lock").open("a") as lock, tempfile.TemporaryDirectory(prefix="launch-", dir=state) as stage:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        local_tmp = state / "tmp"
        if not local_tmp.exists():
            local_tmp.mkdir(mode=0o700)
            os.chown(local_tmp, UID, UID)
        stage = Path(stage)
        mirrors, originals = {}, {}
        modules = stage / "modules"
        live = getattr(args, "live_view", False)
        public_modules(workspace, modules, workspace.parents[5] if live else None)
        witness = state / "last-success.json"
        prepare = None
        if build:
            # Only the supervisor can write the companion receipt beside Qt's temporary script.
            # Build output and project-controlled stdout are deliberately kept separate from it.
            inputs = {}
            version = candidate_version(workspace, input_files=inputs)
            key = None if mode == "test" else build_key(args, work_key, workspace, modules, version)
            evidence = dict(kind="build", system=build, mode=mode, cwd=args.cwd, candidate_version=version,
                            input_files=inputs)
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
                command = ["/bin/sh", "-ec", 'cmake -S . -B "$1" -DCMAKE_BUILD_TYPE=Debug && cmake --build "$1" --config Debug',
                           "cmake-build", artifacts]
                if mode == "test":
                    prepare = command
                    command = ["ctest", "--test-dir", artifacts, "-C", "Debug", "--no-tests=error", "--output-on-failure"]
        else:
            command = args.command[1:]
            for i, s in enumerate(() if live else scopes):
                originals[s] = inventory(workspace / s)
                mirrors[s] = stage / ("scope-" + str(i))
                make_owner_tree(workspace / s, mirrors[s], originals[s])
        # Any executing build or shell can change its private /tmp. Discard the old
        # witness before launch, including on cancellation, timeout and failure.
        witness.unlink(missing_ok=True)
        jail = stage / "root"
        jail.mkdir(mode=0o755)
        descriptor = stage / "config.json"
        descriptor.write_text(json.dumps(dict(jail=str(jail), workspace=str(workspace), modules=str(modules),
                                              mirrors={str(s):str(p) for s,p in mirrors.items()}, temp=str(local_tmp),
                                              cwd=str(relative(args.cwd)), command=command, test=mode == "test", prepare=prepare)))
        require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
        runner = ["/usr/bin/unshare", "--mount", "--propagation", "private", "--net", "--uts", "--ipc",
                  "--pid", "--fork", "--kill-child=KILL", "/usr/bin/python3", "-I", str(Path(__file__).resolve()),
                  "--inner", str(descriptor)]
        # If Windows/Qt disappears, the independent guest timeout and owner
        # pipe stop the namespace init and all descendants (including daemons).
        owner = os.getpid()
        def follow_owner():
            checked(libc.prctl(1, signal.SIGKILL, 0, 0, 0), "parent death signal")
            if os.getppid() != owner:
                os._exit(125)
        process = subprocess.Popen(runner, stdin=subprocess.DEVNULL, close_fds=True, preexec_fn=follow_owner)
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
            require(candidate_version(workspace) == version, "candidate changed during build")
            if mode == "plugin" and code == 0:
                plugin = exact_dir(output) / "plugin.so"
                info = plugin.lstat()
                require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_size > 0,
                        "no ordinary Go plugin produced in the ticket artifact directory")
                evidence["artifact_path"] = artifacts + "/plugin.so"
            emit_build(dict(evidence, ok=code == 0, exit_code=code, artifact_dir=artifacts,
                            reused=False, original_call_id=args.build_call, evidence_kind="executed"))
            if code == 0 and key and key == build_key(args, work_key, workspace, modules, version):
                # stage and state share a filesystem and only root can write either.
                saved = stage / "success.json"
                saved.write_text(json.dumps(dict(key=key, original_call_id=args.build_call)), encoding="utf-8")
                os.replace(saved, witness)
        else:
            changed = publish(workspace, mirrors, originals)
            if args.command_receipt:
                # Only the outer supervisor can reach Qt's per-invocation staging directory.
                with Path(__file__).with_name("command-result.json").open("x", encoding="utf-8") as receipt:
                    json.dump(dict(exit_code=code, workspaceChanged=changed), receipt)
        return code


if __name__ == "__main__":
    try:
        if sys.argv[1:2] == ["--inner"]:
            inner(Path(sys.argv[2]))
        else:
            parser = argparse.ArgumentParser(description=__doc__)
            parser.add_argument("--workspace", required=True)
            parser.add_argument("--live-view", action="store_true")
            parser.add_argument("--writable", action="append", required=True)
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
