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
MEMORY = Path("/dev/shm")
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
    require(args.live_view and workspace.parent == Path(__file__).resolve().parent,
            "expected a private ticket view beside the supervisor")
    parent = exact_dir(Path(args.live_view))
    require(workspace.name == "workspace" and parent.parent.name == "tickets"
            and parent.parent.parent.parent.name == "workspaces", "private ticket workspace required")
    manifest = parent / "identity.json"
    require(manifest.is_file() and not manifest.is_symlink(), "missing ticket identity")
    identity = json.loads(manifest.read_bytes())
    require(isinstance(identity.get("projectRoot"), str) and identity["projectRoot"]
            and "group" not in identity and isinstance(identity.get("workspaceId"), str) and identity["workspaceId"],
            "invalid project workspace binding")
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
    # A build never mounts writable mirrors. Empty scopes do not contribute
    # files and consequently have no directory in the build view.
    for s in [relative(args.cwd)] if args.build_system else [*scopes, relative(args.cwd)]:
        exact_dir(workspace / s)
    key = [str(parent), project, identity["actorId"], number, identity["workspaceId"]]
    return workspace, scopes, hashlib.sha256(json.dumps(key).encode()).hexdigest(), parent.parents[3]


def portable(name):
    stem = name.split(".")[0].upper()
    return (name.casefold() not in {".git", ".agentapp-scratch"} and not any(ord(c) < 32 or c in '<>:"/\\|?*' for c in name)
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


def prepare_memory():
    """Use a per-invocation tmpfs. Last namespace exit frees it even on SIGKILL."""
    require(os.geteuid() == 0, "missing namespace launcher privileges")
    source = globals().get("_HOST_SOURCE")
    if source is None:
        source = Path(__file__).read_bytes()
    checked(libc.unshare(0x00020000), "unshare scratch mounts")  # CLONE_NEWNS
    mount(None, "/", flags=(1 << 18) | (1 << 14))  # MS_PRIVATE | MS_REC
    mount("tmpfs", MEMORY, "tmpfs", flags=2 | 4, data="mode=0700")
    (MEMORY / "isolated_exec.py").write_bytes(source)
    if "_HOST_LIMITS" in globals():
        (MEMORY / "DocumentLimits.def").write_bytes(_HOST_LIMITS)
    for key in ("TMPDIR", "TEMP", "TMP", "HOME", "XDG_CACHE_HOME"):
        os.environ[key] = str(MEMORY)


@contextmanager
def directory_lock(path, *, wait):
    descriptor = os.open(path, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | (0 if wait else fcntl.LOCK_NB))
        yield
    finally:
        os.close(descriptor)


def evidence_dir(path):
    # The authenticated ticket directory is outside every guest mount.
    # Its ACL is inherited on DrvFS, where Unix mode bits are synthetic.
    path.mkdir(mode=0o700, exist_ok=True)
    return exact_dir(path)


def digest_file(path, destination=None):
    digest = hashlib.sha256()
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as stream:
        info = os.fstat(stream.fileno())
        require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_size, "invalid plugin file")
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
            if destination is not None:
                destination.write(block)
    return digest.hexdigest()


def read_artifact(directory, destination=None):
    # Only a verified plugin may enter a namespace. Never mount the host evidence directory.
    require(re.fullmatch(r"build-[a-f0-9]{64}", directory.name), "invalid plugin identity")
    exact_dir(directory)
    if destination is None:
        digest = digest_file(directory / "plugin.so")
    else:
        destination.mkdir(mode=0o755)
        with (destination / "plugin.so").open("xb") as plugin:
            digest = digest_file(directory / "plugin.so", plugin)
    proof = directory / "sha256"
    require(directory.name == "build-" + digest and ordinary(proof) and proof.stat().st_size == 64
            and proof.read_bytes() == digest.encode(),
            "invalid plugin proof")
    return digest


def ordinary(path):
    info = path.lstat()
    return stat.S_ISREG(info.st_mode) and info.st_nlink == 1


def transaction_stamp(slot):
    # Bind the marker to this ticket generation and this exact publication directory.
    token = hashlib.sha256(f"{slot.parent.name}:{slot.stat().st_ino}".encode()).hexdigest()
    return slot / token


def recover_publication(state):
    """Under the exclusive ticket lock, retire only this supervisor's interrupted transaction."""
    slot = state / "publication"
    if not os.path.lexists(slot):
        return
    exact_dir(slot)
    entries = set(slot.iterdir())
    if entries:
        marker = transaction_stamp(slot)
        witness, plugin = slot / "witness.json", slot / "plugin"
        require(marker in entries and ordinary(marker) and marker.stat().st_size == 0
                and entries <= {marker, witness, plugin}, "unrecognized publication slot")
        files = [witness] if witness in entries else []
        if plugin in entries:
            parts = set(exact_dir(plugin).iterdir())
            require(parts <= {plugin / "plugin.so", plugin / "sha256"}, "unexpected plugin transaction contents")
            files.extend(parts)
        require(all(ordinary(item) for item in files), "unexpected publication link")
        for item in files:
            item.unlink()
        if plugin in entries:
            plugin.rmdir()
        marker.unlink()
    slot.rmdir()


@contextmanager
def publication(state):
    slot = state / "publication"
    slot.mkdir(mode=0o700)
    transaction_stamp(slot).touch(exist_ok=False)
    try:
        yield slot
    finally:
        recover_publication(state)


def publish_artifact(products, output):
    # Copy across volumes, then commit atomically on the ticket volume.
    evidence_dir(products)
    with publication(products.parent) as slot:
        pending = slot / "plugin"
        pending.mkdir(mode=0o700)
        with (pending / "plugin.so").open("xb") as plugin:
            digest = digest_file(exact_dir(output) / "plugin.so", plugin)
            plugin.flush()
            os.fsync(plugin.fileno())
        with (pending / "sha256").open("xb") as proof:
            proof.write(digest.encode())
        # Equal plugin bytes share a verified object, even on a fresh build.
        # The per-execution receipt remains distinct from this storage key.
        destination = products / ("build-" + digest)
        if os.path.lexists(destination):
            require(read_artifact(destination) == digest, "conflicting plugin bytes")
            os.utime(destination, follow_symlinks=False)
        else:
            os.rename(pending, destination)
    return dict(name=destination.name, sha256=digest)


def retire_artifacts(state, max_age=7 * 24 * 3600):
    """Run under the generation lock. Missing ownership evidence is not permission to delete."""
    products = state / "plugins"
    if not products.exists():
        return
    try:
        ticket = exact_dir(state).parent
        witness = state / "last-success.json"
        keep = set()
        manifest = ticket / "identity.json"
        if not ordinary(manifest):
            return
        identity = json.loads(manifest.read_bytes())
        if not isinstance(identity, dict) or not identity.get("workspaceId") or not identity.get("projectRoot"):
            return
        # A pre-grant marker is not a plugin claim. Ignore only the exact
        # shape written by beginExecution and only after a proven later build.
        # Neither the marker nor a verification barrier is modified here.
        latest_pending = latest_success = 0
        for proof in ticket.glob("build-inputs-*.json"):
            if not ordinary(proof):
                return
            record = json.loads(proof.read_bytes())
            if not isinstance(record, dict):
                return
            revision = record.get("revision")
            if (type(record.get("version")) is not int or record["version"] != 1
                    or type(revision) is not int or not 0 < revision <= 2147483647
                    or proof.name != f"build-inputs-{revision}.json"
                    or record.get("workspaceId") != identity["workspaceId"]
                    or not isinstance(record.get("callId"), str) or not record["callId"].strip()):
                return
            if "pending" in record:
                if record["pending"] is not True or len(record) != 5:
                    return
                latest_pending = max(latest_pending, revision)
                continue
            mode, system, files = record.get("mode"), record.get("system"), record.get("files")
            if (record.get("root") != identity["projectRoot"] or system not in {"cmake", "go"}
                    or mode not in {"test", "default", "plugin"} or (mode == "plugin" and system != "go")
                    or not isinstance(files, dict) or not files
                    or not all(all(part and portable(part) for part in name.split("/"))
                               and re.fullmatch("[0-9a-f]{64}", sha) for name, sha in files.items())
                    or record.get("candidate") != manifest_digest(sorted(files.items()))):
                return
            if mode == "plugin":
                sha = record["pluginSha256"]
                if not re.fullmatch("[0-9a-f]{64}", sha):
                    return
                keep.add("build-" + sha)
            elif "pluginSha256" in record:
                return
            latest_success = max(latest_success, revision)
        if latest_pending and latest_pending >= latest_success:
            return
        if os.path.lexists(witness):
            if not ordinary(witness):
                return
            cached = json.loads(witness.read_bytes())
            if not isinstance(cached, dict) or "pending" in cached:
                return
            plugin = cached["plugin"]
            if plugin is not None:
                sha = plugin["sha256"]
                if not re.fullmatch("[0-9a-f]{64}", sha) or plugin["name"] != "build-" + sha:
                    return
                keep.add(plugin["name"])
        cutoff = time.time() - max_age
        for entry in exact_dir(products).iterdir():
            if (entry.name in keep or not re.fullmatch(r"build-[0-9a-f]{64}",entry.name)
                    or entry.lstat().st_mtime >= cutoff):
                continue
            if (set(exact_dir(entry).iterdir()) != {entry / "plugin.so", entry / "sha256"}
                    or entry.name != "build-" + read_artifact(entry)):
                continue
            # Reuse the crash-recoverable publication slot for retirement.
            with publication(state) as slot:
                os.rename(entry,slot / "plugin")
    except (KeyError, TypeError, ValueError, OSError, RecursionError):
        # Preserve unrecognized or unreadable evidence for inspection.
        return


def publish_witness(path, record):
    with publication(path.parent) as slot:
        transaction = slot / "witness.json"
        with transaction.open("x", encoding="utf-8") as stream:
            json.dump(record, stream)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(transaction, path)


def manifest_digest(manifest):
    return hashlib.sha256(json.dumps(manifest, separators=(",", ":")).encode()).hexdigest()


def candidate_version(root, *, input_files=None):
    # The build view contains only manifest files and their ancestor directories.
    manifest = sorted((p.as_posix(), digest.hex()) for p, digest in inventory(root).items()
                      if digest is not None)
    if input_files is not None:
        # Keep the exact input bytes' digests alongside the private build receipt.
        # Both fresh and cached successes must refer to this same inventory.
        input_files.update(manifest)
    return manifest_digest(manifest)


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
        if "_HOST_GUEST_ID" in globals():
            # A new VM boots per call. Its immutable kernel and initramfs were
            # verified by the host, never supplied via a command environment.
            guest = globals()["_HOST_GUEST_ID"]
            require(isinstance(guest, str) and re.fullmatch(r"[a-f0-9]{64}", guest), "invalid guest identity")
            runtime = ["image", guest]
        else:
            # On a persistent Linux host, replacements with preserved size
            # and mtime still change the inode or ctime.
            roots = [str(Path("/usr") / part) for part in TOOL_DIRS if (Path("/usr") / part).is_dir()]
            files = subprocess.run(["/usr/bin/find", "-H", *roots, "-xdev", "-printf", r"%p\0%D:%i:%m:%s:%C@\0"],
                                   capture_output=True, check=True, timeout=10)
            runtime = ["host", hashlib.sha256(files.stdout).hexdigest(),
                       Path("/proc/sys/kernel/random/boot_id").read_text().strip()]
        ingredients = [work_key, args.build_revision, args.build_system, args.build_mode or "default", builder,
                       str(relative(args.cwd)), version,
                       candidate_version(modules),
                       hashlib.sha256((MEMORY / "isolated_exec.py").read_bytes()).hexdigest(),
                       runtime]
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
              "--pid", "--fork", "--kill-child=KILL", "/usr/bin/python3", "-I", "-B", str(MEMORY / "isolated_exec.py"),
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
    # Use the same contract as the host validator, outside the guest workspace.
    source = (MEMORY if "_HOST_LIMITS" in globals() else Path(__file__).resolve().parent) / "DocumentLimits.def"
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
    with tempfile.TemporaryDirectory(dir=MEMORY) as base:
        stage = Path(base)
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


def authorize_execution(args):
    # Before the shell or any project code can produce stdout. The owner
    # records its test barrier here, after all workspace and tool checks.
    if not args.await_owner:
        return
    require(args.watch_stdin, "execution grant requires a live owner")
    ready = b"AGENTAPP_READY"
    if args.wsl_retirement:
        # The WSL launcher is not the parent of Linux workloads. Adopt orphaned
        # namespace descendants here, including PID 1 if unshare is killed.
        require(args.ticket and args.live_view and not args.project and not args.child_test,
                "retirement requires a private ticket")
        checked(libc.prctl(36, 1, 0, 0, 0), "set child subreaper")
        secret = os.urandom(32)
        digest = hashlib.sha256(secret).hexdigest()
        # Outside the guest workspace, inside this owner's leased staging
        # directory. Even a lost READY creates no detached proof file.
        args.retirement = (exact_dir(Path(args.workspace)).parent / "process.retired", secret)
        ready += b" " + digest.encode("ascii")
    sys.stdout.buffer.write(ready + b"\n")
    sys.stdout.buffer.flush()
    require(select.select([0], [], [], 15)[0] and os.read(0, 1) == b"G",
            "execution grant denied")


def supervised(args):
    try:
        return run(args)
    finally:
        if hasattr(args, "retirement"):
            # Only this trusted supervisor can reveal the committed bytes.
            # No receipt on a forced supervisor death or an inconclusive wait.
            while True:
                try:
                    os.waitpid(-1, 0)
                except ChildProcessError as exc:
                    if exc.errno != errno.ECHILD:
                        raise
                    break
            path, secret = args.retirement
            with path.open("xb") as proof:
                proof.write(secret)
                proof.flush()
                os.fsync(proof.fileno())


def normalize_guest_names(workspace):
    """Restore Qt's NFC spelling on the private Linux copy before any project code runs."""
    import unicodedata

    # Neither a shared mount nor a native Linux workspace is a rename target.
    root = exact_dir(Path(workspace))
    require(Path(__file__).parent == Path("/agent/run") and root == Path("/agent/run/workspace"),
            "unexpected guest workspace")

    def visit(directory):
        original = directory.stat()
        changed = False
        seen = set()
        for path in list(directory.iterdir()):
            info = path.lstat()
            require(stat.S_ISDIR(info.st_mode) or (stat.S_ISREG(info.st_mode) and info.st_nlink == 1),
                    "invalid guest workspace entry")
            name = unicodedata.normalize("NFC", path.name)
            key = name.casefold()
            require(portable(name) and key not in seen, "ambiguous guest workspace entry")
            seen.add(key)
            if name != path.name:
                target = directory / name
                require(not os.path.lexists(target), "conflicting guest workspace names")
                path.rename(target)
                path = target
                changed = True
            if stat.S_ISDIR(info.st_mode):
                visit(path)
        if changed:
            os.utime(directory, ns=(original.st_atime_ns, original.st_mtime_ns), follow_symlinks=False)

    visit(root)


def run(args):
    require(os.geteuid() == 0, "a trusted Linux namespace launcher with mount privileges is required")
    if "_HOST_GUEST_ID" in globals():
        require(isinstance(_HOST_GUEST_ID, str) and re.fullmatch(r"[a-f0-9]{64}", _HOST_GUEST_ID),
                "invalid guest identity")
        normalize_guest_names(args.workspace)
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
        exact_dir(workspace / target)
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
        stage = MEMORY
        # Only ticket build evidence outlives a command. Neither the guest's home
        # nor its writable project mirror is ever used as a publication source.
        state = stage
        if work_key:
            parent = exact_dir(Path(args.live_view))
            state = evidence_dir(parent / ("isolation-" + work_key))
            locks.enter_context(directory_lock(state, wait=False))
            recover_publication(state)
            retire_artifacts(state)
        local_tmp = stage / "tmp"
        local_tmp.mkdir(mode=0o700)
        os.chown(local_tmp, UID, UID)
        mirrors = {}
        modules = stage / "modules"
        public_modules(workspace, modules, profile)
        witness = state / "last-success.json"
        products = state / "plugins"
        plugins = []
        artifact = None
        prepare = None
        if build:
            # Only the supervisor can write the companion receipt outside the guest.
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
            if key and not args.build_fresh and witness.is_file() and not witness.is_symlink():
                try:
                    previous = json.loads(witness.read_bytes())
                    if mode == "plugin" and isinstance(previous, dict) and previous.get("key") == key:
                        artifact = previous.get("plugin")
                        require(isinstance(artifact, dict) and isinstance(artifact.get("name"), str)
                                and re.fullmatch(r"build-[a-f0-9]{64}", artifact["name"])
                                and read_artifact(exact_dir(products) / artifact["name"]) == artifact.get("sha256"),
                                "missing or changed cached plugin")
                except (OSError, ValueError):
                    previous = {}
                if isinstance(previous, dict) and previous.get("key") == key and previous.get("original_call_id"):
                    require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
                    if artifact:
                        evidence["plugin_sha256"] = artifact["sha256"]
                    authorize_execution(args)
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
                for product in exact_dir(products).glob("build-*"):
                    copy = stage / product.name
                    read_artifact(product, copy)
                    plugins.append(str(copy))
        jail = stage / "root"
        jail.mkdir(mode=0o755)
        descriptor = stage / "config.json"
        descriptor.write_text(json.dumps(dict(jail=str(jail), workspace=str(workspace), modules=str(modules), plugins=plugins,
                                              mirrors={str(s):str(p) for s,p in mirrors.items()}, temp=str(local_tmp),
                                              cwd=str(relative(args.cwd)), command=command, test=mode == "test", prepare=prepare)))
        require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
        authorize_execution(args)
        # Keep the last durable success until this execution is authorized.
        witness.unlink(missing_ok=True)
        # If Windows/Qt disappears, the independent guest timeout and owner
        # pipe stop the namespace init and all descendants (including daemons).
        process = launch_namespace(descriptor)
        deadline = time.monotonic() + args.timeout
        timed_out = False
        try:
            while process.poll() is None:
                require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
                if time.monotonic() >= deadline:
                    timed_out = True
                    break
                time.sleep(0.04)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        require(not args.watch_stdin or not watch.poll(0), "execution owner disconnected")
        # An actual program can also exit 124. Only the private supervisor
        # receipt can attest a timeout after the namespace was stopped.
        if timed_out:
            if build:
                emit_build(dict(kind="build", ok=False, exit_code=124, code="TIMEOUT"))
            elif args.command_receipt:
                with Path(__file__).with_name("command-result.json").open("x", encoding="utf-8") as receipt:
                    json.dump(dict(exit_code=124, code="TIMEOUT", workspaceChanged=False), receipt)
            return 124
        code = process.returncode if process.returncode >= 0 else 128 - process.returncode
        if build:
            if mode == "test":
                require((stage / "test-mount").read_bytes() == b"ro", "missing read-only test mount proof")
                evidence["source_read_only"] = True
            require(candidate_version(workspace) == version, "candidate changed during build")
            if mode == "plugin" and code == 0:
                artifact = publish_artifact(products, output)
                artifacts = "/tmp/" + artifact["name"]
                evidence["plugin_sha256"] = artifact["sha256"]
                evidence["artifact_path"] = artifacts + "/plugin.so"
            emit_build(dict(evidence, ok=code == 0, exit_code=code, artifact_dir=artifacts,
                            reused=False, original_call_id=args.build_call, evidence_kind="executed"))
            if code == 0 and key and key == build_key(args, work_key, workspace, modules, version, builder):
                publish_witness(witness, dict(key=key, original_call_id=args.build_call, plugin=artifact))
        elif args.command_receipt:
            # Only the outer supervisor can reach Qt's per-invocation staging directory.
            with Path(__file__).with_name("command-result.json").open("x", encoding="utf-8") as receipt:
                json.dump(dict(exit_code=code, workspaceChanged=False), receipt)
        return code


if __name__ == "__main__":
    try:
        if sys.argv[1:2] != ["--inner"]:
            prepare_memory()
        if sys.argv[1:] == ["--probe"]:
            with tempfile.TemporaryDirectory(dir=MEMORY) as empty:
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
            parser.add_argument("--await-owner", action="store_true")
            parser.add_argument("--wsl-retirement", action="store_true")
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
            sys.exit(supervised(parser.parse_args()))
    except (OSError, ValueError, KeyError, RuntimeError) as exc:
        print("AgentApp isolation: " + str(exc), file=sys.stderr)
        sys.exit(125)
