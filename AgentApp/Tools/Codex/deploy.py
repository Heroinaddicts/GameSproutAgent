"""Build, deploy or verify AgentApp's private GameSproutCodex runtime."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple


def load_build_tools():
    # Python -I deliberately leaves the script directory off sys.path.
    path = Path(__file__).resolve().with_name("build_tools.py")
    spec = importlib.util.spec_from_file_location("agentapp_codex_build_tools", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


build_tools = load_build_tools()
ROOT = Path(__file__).resolve().parents[3]
MANIFEST = "manifest.json"
SCHEMA = "agentapp-codex-runtime-v2"
WINDOWS = os.name == "nt"
DARWIN = sys.platform == "darwin"
PACKAGES = {"codex": "codex-cli"}
if WINDOWS:
    PACKAGES.update({
        "codex-code-mode-host": "codex-code-mode-host",
        "codex-exec-server": "codex-exec-server-cli",
        "codex-command-runner": "codex-windows-sandbox",
        "codex-windows-sandbox-setup": "codex-windows-sandbox",
    })
BINARIES = {name + (".exe" if WINDOWS else ""): name for name in PACKAGES}
SHA = re.compile("[0-9a-f]{40}")
TARGET = re.compile(r"[A-Za-z0-9_]+(?:-[A-Za-z0-9_.]+)+")
PROFILE = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_-]*")
PE_MACHINES = {
    "arm64": 0xaa64, "aarch64": 0xaa64,
    "x64": 0x8664, "amd64": 0x8664, "x86_64": 0x8664,
    "win32": 0x014c, "x86": 0x014c, "i686": 0x014c,
}
WINDOWS_TARGETS = {0xaa64: "aarch64-pc-windows-msvc", 0x8664: "x86_64-pc-windows-msvc",
                   0x014c: "i686-pc-windows-msvc"}
MACH_CPUS = {"arm64": 0x0100000c, "x86_64": 0x01000007}
DARWIN_TARGETS = {MACH_CPUS["arm64"]: "aarch64-apple-darwin", MACH_CPUS["x86_64"]: "x86_64-apple-darwin"}


def ascii_text(value):
    return str(value).encode("ascii", "backslashreplace").decode("ascii")


def failure_detail(error):
    if isinstance(error, subprocess.CalledProcessError):
        detail = error.stderr or ""
        if isinstance(detail, bytes):
            detail = detail.decode("utf-8", "backslashreplace")
        program = error.cmd[0] if isinstance(error.cmd, (list, tuple)) and error.cmd else "process"
        return f"{program} exited with code {error.returncode}. {detail.strip()}".rstrip()
    if isinstance(error, OSError):
        message = {FileNotFoundError: "file or directory not found", PermissionError: "access denied",
                   NotADirectoryError: "not a directory"}.get(type(error), str(error))
        return f"{message}: {error.filename}" if error.filename else message
    return str(error)


class VerifiedPackage(NamedTuple):
    data: dict
    manifest_sha256: str


def unique_object(pairs):
    data = dict(pairs)
    if len(data) != len(pairs):
        raise ValueError("Duplicate JSON field")
    return data


def git(folder, *args):
    try:
        return build_tools.git(folder, *args)
    except (OSError, subprocess.CalledProcessError, ValueError) as exc:
        raise ValueError(f"Git {args[0]} in {folder} failed (AGENTAPP_CODEX_GIT): {failure_detail(exc)}") from exc


def pinned_sha():
    entry = git(ROOT, "ls-tree", "HEAD", "--", "codex_source").split()
    if (len(entry) != 4 or entry[:2] != ["160000", "commit"] or entry[3] != "codex_source"
            or not SHA.fullmatch(entry[2])):
        raise ValueError("HEAD does not register codex_source as a submodule")
    return entry[2]


def check_source(sha):
    source = ROOT / "codex_source"
    if (pinned_sha() != sha or Path(git(source, "rev-parse", "--show-toplevel")).resolve() != source.resolve()
            or git(source, "rev-parse", "HEAD") != sha):
        raise ValueError("codex_source is not checked out at the registered commit " + sha)
    if git(source, "status", "--porcelain", "--untracked-files=normal"):
        raise ValueError("codex_source has local changes")


def compiler_override(name):
    return re.fullmatch(
        r"RUSTFLAGS|RUSTC(?:_WRAPPER|_WORKSPACE_WRAPPER|_BOOTSTRAP)?|CARGO_ENCODED_RUSTFLAGS|"
        r"CARGO_PROFILE_.*|CARGO_BUILD_(?:RUSTC.*|RUSTFLAGS)|CARGO_TARGET_.*_RUSTFLAGS|"
        r"CARGO_(?:CONFIG|ENV|PATCH|PATHS)(?:_.*)?", name.upper())


def check_config(path, *, explicit=False, managed_home=False):
    # Cargo reads ancestor and user configs in addition to --config. Only the
    # pinned workspace itself may provide compiler settings.
    try:
        import tomllib
    except ImportError as exc:
        raise ValueError("Checking external Cargo configuration requires Python 3.11+") from exc
    ordinary(path)
    try:
        with path.open("rb") as stream:
            config = tomllib.load(stream)
    except ValueError as exc:
        raise ValueError(f"Invalid Cargo configuration {path}: {exc}") from exc
    # A managed Cargo home may configure the dependency mirror. Do not let
    # implicit ancestor configs select sources, inject tools or set variables.
    if not explicit and (set(config) & {"env", "target", "registry", "registries", "net"}
                         or ("source" in config and not managed_home)):
        raise ValueError(f"Implicit Cargo tool or source configuration: {path}. "
                         "Use AGENTAPP_CODEX_CARGO_CONFIG for an explicit file.")
    if not all(isinstance(config.get(section, {}), dict) for section in ("profile", "build", "target", "env")):
        raise ValueError(f"Invalid Cargo configuration tables: {path}")
    # Explicit configs can supply a target linker and native dependency
    # settings, but cannot replace the selected toolchain or build options.
    if (set(config) & {"include", "patch", "paths", "unstable"} or "release" in config.get("profile", {})
            or set(config.get("build", {})) & {"rustc", "rustc-wrapper", "rustc-workspace-wrapper", "rustflags",
                                               "target", "target-dir", "build-dir"}
            or any(not isinstance(item, dict) or "rustflags" in item for item in config.get("target", {}).values())
            or any(compiler_override(name) or name.upper().startswith(("GIT_", "RUSTUP_", "CARGO_")) or
                   name.upper() in {"STABLE_GIT_COMMIT", "PATH", "CARGO", "HOME", "USERPROFILE"}
                   for name in config.get("env", {}))):
        raise ValueError(f"Unexpected Cargo compiler or source override: {path}")


def check_build_options(workspace, config):
    home = build_tools.cargo_home()
    for folder in [home, *(parent / ".cargo" for parent in workspace.parent.parents)]:
        for filename in ("config", "config.toml"):
            path = folder / filename
            if path != config and os.path.lexists(path):
                check_config(path, managed_home=folder == home)
    if config:
        try:
            check_config(config, explicit=True)
        except (ValueError, OSError) as exc:
            raise ValueError(f"Check AGENTAPP_CODEX_CARGO_CONFIG ({config}). {failure_detail(exc)}") from exc


def cargo_owners(metadata, workspace):
    if Path(metadata["workspace_root"]).resolve() != workspace:
        raise ValueError("Unexpected Cargo workspace")
    owners = {}
    for package in metadata["packages"]:
        for target in package["targets"]:
            name = target["name"]
            if name not in PACKAGES or target["kind"] != ["bin"]:
                continue
            if (name in owners or package["name"] != PACKAGES[name] or not package["id"]
                    or package["id"] not in metadata["workspace_members"]
                    or not Path(package["manifest_path"]).resolve().is_relative_to(workspace)):
                raise ValueError(f"Unexpected Cargo package for {name}")
            owners[name] = package["id"]
    if owners.keys() != PACKAGES.keys():
        raise ValueError("Missing required Cargo bin targets")
    return owners


def check_artifact(binary, item, profile):
    name = BINARIES[binary]
    if (not isinstance(item, dict)
            or set(item) != {"package", "bin", "opt_level", "debug_assertions", "test"}
            or item["package"] != PACKAGES[name] or item["bin"] != name
            or not isinstance(item["opt_level"], str) or type(item["debug_assertions"]) is not bool
            or item["test"] is not False
            or (profile == "release" and (item["opt_level"] != "3" or item["debug_assertions"]))):
        raise ValueError(f"Invalid {profile} Cargo artifact for {name}")


def build(target_dir, profile, target, sha, config, *, offline=False):
    workspace = ROOT / "codex_source" / "codex-rs"
    if profile == "release":
        check_build_options(workspace, config)
    cargo, env = build_tools.cargo_command(workspace, sha, target, config, profile == "release", offline=offline)

    def run(*args):
        try:
            return subprocess.check_output([*cargo, *args], cwd=workspace, env=env,
                                           encoding="utf-8", stderr=subprocess.PIPE)
        except (OSError, subprocess.CalledProcessError, UnicodeError) as exc:
            hint = ("Pre-fetch locked Rust dependencies for the selected target in AGENTAPP_CODEX_CARGO_HOME. "
                    if offline else "")
            raise ValueError(f"cargo {args[0]} failed (tool={cargo[0]}, workspace={workspace}). "
                             f"Check AGENTAPP_CODEX_CARGO and AGENTAPP_CODEX_RUSTC. {hint}{failure_detail(exc)}") from exc

    owners = cargo_owners(json.loads(run("metadata", "--locked", "--no-deps", "--format-version=1"),
                                    object_pairs_hook=unique_object), workspace)
    target_dir = target_dir.resolve()
    command = ["build", "--locked", "--target-dir", target_dir, "--message-format=json-render-diagnostics"]
    if target:
        command.extend(["--target", target])
    command.extend(["--release"] if profile == "release" else ["--profile", profile])
    for package in sorted(set(PACKAGES.values())):
        command.extend(["--package", package])
    for name in PACKAGES:
        command.extend(["--bin", name])
    messages = run(*command)
    output = target_dir / (target or "") / ("debug" if profile == "dev" else profile)
    sources, artifacts = {}, {}
    finished = False
    for line in messages.splitlines():
        record = json.loads(line, object_pairs_hook=unique_object)
        if finished:
            raise ValueError("Unexpected Cargo output after build-finished")
        if record["reason"] == "build-finished":
            finished = record["success"] is True
            if not finished:
                raise ValueError("Cargo did not finish successfully")
        if record["reason"] != "compiler-artifact" or record.get("executable") is None:
            continue
        path = Path(record["executable"])
        binary = path.name
        name = BINARIES.get(binary)
        if (not name or binary in sources or record["target"]["kind"] != ["bin"]
                or record["target"]["name"] != name or record["package_id"] != owners[name]
                or path != output / binary or path.resolve(strict=True) != path):
            raise ValueError(f"Unexpected or duplicate Cargo executable: {path}")
        item = {"package": PACKAGES[name], "bin": name,
                **{key: record["profile"][key] for key in ("opt_level", "debug_assertions", "test")}}
        check_artifact(binary, item, profile)
        sources[binary] = path
        artifacts[binary] = item
    if not finished or sources.keys() != BINARIES.keys():
        raise ValueError("Missing Cargo build-finished or required executables")
    check_source(sha)
    return sources, {"kind": "cargo", "profile": profile, "target": target or "host",
                     "locked": True, "build_finished": finished, "artifacts": artifacts}


def ordinary(path, directory=False):
    info = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    if not kind(info.st_mode) or (WINDOWS and info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise ValueError(f"Unexpected file type or link: {path}")
    return info


def check_macho(stream, machine, path):
    """Require one little-endian 64-bit executable, never a fat file, dylib or object."""
    header = stream.read(32)
    expected = DARWIN_TARGETS[machine]
    if len(header) != 32:
        raise ValueError(f"Truncated Mach-O for {expected}: {path}")
    magic, cpu, _, kind, count, size, _, _ = struct.unpack("<8I", header)
    if magic != 0xfeedfacf or cpu != machine or kind != 2:
        raise ValueError(f"Expected macOS Mach-O executable for {expected}: {path}")
    if size > os.fstat(stream.fileno()).st_size - 32 or count > size // 8:
        raise ValueError(f"Invalid Mach-O load command table for {expected}: {path}")
    macos = False
    for _ in range(count):
        command = stream.read(8)
        if len(command) != 8:
            raise ValueError(f"Truncated Mach-O load command for {expected}: {path}")
        cmd, length = struct.unpack("<II", command)
        if length < 8 or length % 8 or length > size:
            raise ValueError(f"Invalid Mach-O load command for {expected}: {path}")
        # LC_BUILD_VERSION platform MACOS is 1. Reject iOS, tvOS, watchOS and simulators.
        if cmd == 0x32:
            if length < 24 or stream.read(4) != b"\x01\0\0\0":
                raise ValueError(f"Expected macOS build platform for {expected}: {path}")
            macos = True
            stream.seek(-4, os.SEEK_CUR)
        elif cmd == 0x24:  # LC_VERSION_MIN_MACOSX
            if length != 16:
                raise ValueError(f"Invalid minimum macOS version command for {expected}: {path}")
            macos = True
        elif cmd in (0x25, 0x2f, 0x30):
            raise ValueError(f"Non-macOS Mach-O platform for {expected}: {path}")
        stream.seek(length - 8, os.SEEK_CUR)
        size -= length
    if size:
        raise ValueError(f"Inconsistent Mach-O load commands for {expected}: {path}")
    if not macos:
        raise ValueError(f"Missing macOS build platform for {expected}: {path}")


def digest(path, machine=None):
    if not ordinary(path).st_size or (not WINDOWS and not os.access(path, os.X_OK)):
        raise ValueError(f"Missing executable contents or permissions: {path}")
    result = hashlib.sha256()
    with path.open("rb") as stream:
        if machine in DARWIN_TARGETS:
            check_macho(stream, machine, path)
            stream.seek(0)
        elif machine is not None:
            header = stream.read(64)
            offset = int.from_bytes(header[60:64], "little")
            if len(header) != 64 or header[:2] != b"MZ" or offset < 64:
                raise ValueError(f"Invalid Windows executable: {path}")
            stream.seek(offset)
            if stream.read(6) != b"PE\0\0" + machine.to_bytes(2, "little"):
                raise ValueError(f"Expected Windows PE for {WINDOWS_TARGETS[machine]} (0x{machine:04x}): {path}")
            stream.seek(0)
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def evidence_hash(data):
    # Bind the whole set, including per-bin observations, to one build.
    encoded = json.dumps(data, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(encoded).hexdigest()


def manifest(sources, sha, info):
    data = {"schema": SCHEMA, "source_sha": sha, "build": info,
            "files": {name: digest(path) for name, path in sources.items()}}
    return {**data, "evidence_sha256": evidence_hash(data)}


def check_info(info):
    if (not isinstance(info, dict) or not isinstance(info.get("profile"), str)
            or not PROFILE.fullmatch(info["profile"]) or not isinstance(info.get("target"), str)
            or (info["target"] != "host" and not TARGET.fullmatch(info["target"]))):
        raise ValueError("Invalid runtime profile or target")
    if info.get("kind") == "prebuilt" and set(info) == {"kind", "profile", "target"}:
        return
    if (set(info) != {"kind", "profile", "target", "locked", "build_finished", "artifacts"}
            or info["kind"] != "cargo" or info["locked"] is not True or info["build_finished"] is not True
            or not isinstance(info["artifacts"], dict) or info["artifacts"].keys() != BINARIES.keys()):
        raise ValueError("Incomplete Cargo build evidence")
    for name, artifact in info["artifacts"].items():
        check_artifact(name, artifact, info["profile"])


def matches(data, sha, release, target, profile=None):
    info = data["build"]
    return (data["source_sha"] == sha and (not target or info["target"] == target)
            and (not profile or info["profile"] == profile)
            and (not release or (info["kind"] == "cargo" and info["profile"] == "release")))


def installed_runtime(app, release):
    resolved = app.resolve()
    if DARWIN and any(parent.suffix.lower() == ".app" or parent.name.lower() == "macos"
                      and parent.parent.name.lower() == "contents"
                      for path in (app.absolute(), resolved) for parent in path.parents):
        # The signed application seals the entire unmodified package as resources.
        # Never infer a flat install from a missing or redirected bundle component.
        if (not release or resolved != Path(os.path.abspath(app))
                or resolved.parts[-3:] != ("Contents", "MacOS", "AgentApp")
                or resolved.parents[2].suffix != ".app"):
            raise ValueError(f"Expected a direct Release .app/Contents/MacOS/AgentApp path: {app}")
        if ordinary(resolved).st_nlink != 1:
            raise ValueError(f"Unexpected linked bundle executable: {app}")
        resources = resolved.parents[1] / "Resources"
        ordinary(resources, directory=True)
        return resources / "codex-runtime"
    return resolved.parent / "codex-runtime"


def verify(runtime, machine=None):
    ordinary(runtime, directory=True)
    if DARWIN and runtime.resolve(strict=True) != Path(os.path.abspath(runtime)):
        raise ValueError(f"Unexpected link in runtime path: {runtime}")
    path = runtime / MANIFEST
    if not os.path.lexists(path):
        raise ValueError(f"Missing {path}. Use a complete codex-runtime generated by --build. "
                         "Move any existing unmanaged directory aside first.")
    manifest_info = ordinary(path)
    if DARWIN and manifest_info.st_nlink != 1:
        raise ValueError(f"Unexpected linked runtime manifest: {path}")
    raw = path.read_bytes()
    data = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_object)
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        raise ValueError(f"Unsupported runtime manifest: {path}. Preserve the old directory separately "
                         "and deploy a complete codex-runtime generated by --build.")
    if (set(data) != {"schema", "source_sha", "build", "files", "evidence_sha256"}
            or not isinstance(data["source_sha"], str) or not SHA.fullmatch(data["source_sha"])
            or not isinstance(data["files"], dict) or data["files"].keys() != BINARIES.keys()
            or data["evidence_sha256"] != evidence_hash({k: v for k, v in data.items() if k != "evidence_sha256"})):
        raise ValueError(f"Invalid runtime manifest or build evidence: {path}")
    check_info(data["build"])
    if {file.name for file in runtime.iterdir()} != set(BINARIES) | {MANIFEST}:
        raise ValueError(f"Incomplete runtime or unrelated files in {runtime}")
    for name in BINARIES:
        if DARWIN and ordinary(runtime / name).st_nlink != 1:
            raise ValueError(f"Unexpected linked runtime executable: {runtime / name}")
        if digest(runtime / name, machine) != data["files"][name]:
            raise ValueError(f"SHA-256 mismatch: {name}")
    return VerifiedPackage(data, hashlib.sha256(raw).hexdigest())


def write_stamp(path, package):
    # Only use the exact bytes parsed during verification, including line endings.
    content = f'#define AGENTAPP_CODEX_MANIFEST_SHA256 "{package.manifest_sha256}"\n'.encode("ascii")
    path.parent.mkdir(parents=True, exist_ok=True)
    if os.path.lexists(path):
        ordinary(path)
        if path.read_bytes() == content:
            return
    with tempfile.TemporaryDirectory(prefix=".codex-header-", dir=path.parent) as temp:
        pending = Path(temp) / path.name
        pending.write_bytes(content)
        os.replace(pending, path)


def deploy(runtime, sources, data, previous, release, machine=None, donor=None):
    # No existing files are moved until all bytes in the staged package match.
    with tempfile.TemporaryDirectory(prefix=".codex-stage-", dir=runtime.parent) as temp:
        stage = Path(temp) / "new"
        stage.mkdir()
        for name, source in sources.items():
            shutil.copy2(source, stage / name)
        if donor is None:
            (stage / MANIFEST).write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        staged = verify(stage, machine)
        if staged.data != data or (donor is not None and staged != donor):
            raise ValueError("Staged runtime changed")
        if release:
            if pinned_sha() != data["source_sha"]:
                raise ValueError("The registered source changed during deployment")
        if previous is None:
            stage.rename(runtime)
            return staged
        if verify(runtime, machine) != previous:
            raise ValueError("Installed runtime changed during deployment")
        if previous == staged:
            return previous
        backup = Path(temp + ".previous")
        runtime.rename(backup)
        try:
            stage.rename(runtime)
        except OSError:
            backup.rename(runtime)
            raise
        try:
            for name in [*BINARIES, MANIFEST]:
                (backup / name).unlink()
            backup.rmdir()
        except OSError:
            print(ascii_text(f"Runtime updated, previous files remain in {backup}"), file=sys.stderr)
        return staged


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    build_tools.configure(parser)
    parser.add_argument("--app", type=Path, required=True, help="AgentApp executable")
    parser.add_argument("--config", type=str.lower, choices=["release", "debug"], help="default Release outside Debug")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--build", type=Path, metavar="TARGET_DIR", help="build in a dedicated Cargo target directory")
    mode.add_argument("--ensure-release", type=Path, metavar="TARGET_DIR", help="ensure a pinned runtime before linking")
    mode.add_argument("--from-dir", type=Path, help="deploy a verified runtime package or raw Debug executables")
    mode.add_argument("--verify", action="store_true", help="check the installed runtime offline")
    parser.add_argument("--source-sha", help="expected commit, mandatory for raw Debug executables")
    parser.add_argument("--profile", help="Cargo profile (default: release for --build)")
    parser.add_argument("--cargo-config", type=Path, help="local Cargo source configuration file")
    parser.add_argument("--offline", action="store_true",
                        help="use only pre-fetched Cargo dependencies. Does not restrict network access by build.rs")
    parser.add_argument("--release-package", type=Path, metavar="DIR",
                        help="absolute path to a complete Release codex-runtime for --ensure-release")
    parser.add_argument("--stamp", type=Path, help="absolute manifest header path for --ensure-release")
    parser.add_argument("--arch", type=str.lower, choices=MACH_CPUS if DARWIN else PE_MACHINES,
                        help="required for Windows and macOS Release")
    parser.add_argument("--target", help="Rust target triple (must match --arch when specified)")
    args = parser.parse_args()
    build_tools.setup(args, ROOT)
    if args.release_package and (not args.ensure_release or not args.release_package.is_absolute()):
        parser.error("--release-package requires --ensure-release and an absolute codex-runtime directory "
                     "(AGENTAPP_CODEX_RELEASE_PACKAGE)")
    if not args.ensure_release or os.path.lexists(args.app):
        ordinary(args.app)
    app_dir = args.app.resolve().parent
    parents = {args.app.absolute().parent.name.lower(), app_dir.name.lower()}
    release = (args.config or ("debug" if parents == {"debug"} else "release")) == "release"
    if not release and ("release" in parents or args.ensure_release):
        parser.error("Cannot downgrade a Release destination to Debug")
    if args.profile is not None and (not PROFILE.fullmatch(args.profile) or (release and args.profile != "release")):
        parser.error("Release requires the release Cargo profile, other profiles are Debug-only")
    if args.target is not None and not TARGET.fullmatch(args.target):
        parser.error("--target must be a single Rust target triple")
    if WINDOWS and release and not args.arch:
        parser.error("Windows Release requires --arch ARM64, x64 or Win32 to verify the target and PE files")
    if DARWIN and release and not args.arch:
        parser.error("macOS Release requires --arch arm64 or x86_64 to verify the target and Mach-O files")
    machine = (MACH_CPUS if DARWIN else PE_MACHINES).get(args.arch)
    if machine is not None:
        expected = (DARWIN_TARGETS if DARWIN else WINDOWS_TARGETS)[machine]
        if args.target and args.target != expected:
            parser.error(f"--target {args.target} conflicts with --arch {args.arch}. Expected {expected}")
        args.target = expected
        if DARWIN and args.app.exists():
            with args.app.open("rb") as stream:
                check_macho(stream, machine, args.app)
    if args.source_sha is not None and not SHA.fullmatch(args.source_sha.lower()):
        parser.error("--source-sha must be a full 40-character Git SHA")
    runtime = installed_runtime(args.app, release)
    if args.stamp:
        if not args.ensure_release or not args.stamp.is_absolute():
            parser.error("--stamp requires --ensure-release and an absolute header path")
        destination = args.stamp.resolve()
        if (destination.is_relative_to(runtime) or destination == args.app.resolve()
                or (args.release_package and destination.is_relative_to(args.release_package.absolute()))):
            parser.error("--stamp must be separate from AgentApp and codex-runtime")
    target_dir = args.build or args.ensure_release
    sha = pinned_sha() if release or target_dir or not args.source_sha else args.source_sha.lower()
    if args.source_sha and args.source_sha.lower() != sha:
        parser.error("--source-sha must match the registered codex_source commit")
    source = ROOT / "codex_source"
    checked_out = (source / ".git").exists() or (source / "codex-rs").exists()
    if target_dir or (release and checked_out):
        check_source(sha)
    previous = verify(runtime, machine) if os.path.lexists(runtime) else None
    reuse = args.ensure_release and previous and matches(previous.data, sha, True, args.target)
    donor = None
    source_dir = args.release_package or args.from_dir
    if args.verify or reuse:
        data = previous.data if previous else None
    elif source_dir is not None:
        sources = {name: source_dir / name for name in BINARIES}
        if release or os.path.lexists(source_dir / MANIFEST):
            try:
                donor = verify(source_dir, machine)
            except (OSError, ValueError, KeyError, TypeError) as exc:
                option = "--release-package (AGENTAPP_CODEX_RELEASE_PACKAGE)" if args.release_package else "--from-dir"
                raise ValueError(f"Cannot verify {option} {source_dir}: {failure_detail(exc)}. "
                                 "Use a complete codex-runtime generated by --build.") from exc
            # The stamp binds raw manifest bytes, including whitespace and newlines.
            sources[MANIFEST] = source_dir / MANIFEST
            data = donor.data
        else:
            ordinary(source_dir, directory=True)
            if not args.source_sha:
                parser.error("Raw Debug executables require --source-sha")
            data = manifest(sources, sha, {"kind": "prebuilt", "profile": args.profile or "prebuilt",
                                           "target": args.target or "host"})
    else:
        if target_dir.resolve().is_relative_to(runtime):
            parser.error("The Cargo target directory must be outside the installed codex-runtime")
        sources, info = build(target_dir, args.profile or "release", args.target, sha, args.cargo_config,
                              offline=args.offline)
        data = manifest(sources, sha, info)
    if not data or not matches(data, sha, release, args.target, args.profile):
        requested = "AGENTAPP_CODEX_RELEASE_PACKAGE" if args.release_package else "runtime"
        actual = (f"{data['build']['kind']} {data['build']['profile']} {data['build']['target']} "
                  f"at {data['source_sha']}") if data else "missing"
        expected = "cargo release" if release else args.profile or "Debug"
        raise ValueError(f"Invalid {requested} {source_dir or runtime}: {actual}. "
                         f"Expected {expected} {args.target or 'target'} at {sha}. "
                         "Deploy a complete codex-runtime generated by --build.")
    package = previous
    if not (args.verify or reuse):
        if args.ensure_release:
            app_dir.mkdir(parents=True, exist_ok=True)
        package = deploy(runtime, sources, data, previous, release, machine, donor)
    if args.stamp:
        write_stamp(args.stamp, package)
    print(ascii_text(f"Verified {runtime} at {sha} ({data['build']['profile']}, {data['build']['target']})"))


if __name__ == "__main__":
    # VS/MSBuild can decode stdout and stderr using different Windows code pages.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="ascii", errors="backslashreplace")
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(ascii_text(f"Codex deployment failed: {failure_detail(error)}"))
