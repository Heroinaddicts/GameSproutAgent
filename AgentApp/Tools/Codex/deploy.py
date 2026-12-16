"""Build, deploy or verify AgentApp's private GameSproutCodex runtime."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from typing import NamedTuple


ROOT = Path(__file__).resolve().parents[3]
MANIFEST = "manifest.json"
SCHEMA = "agentapp-codex-runtime-v2"
WINDOWS = os.name == "nt"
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


class VerifiedPackage(NamedTuple):
    data: dict
    manifest_sha256: str


def unique_object(pairs):
    data = dict(pairs)
    if len(data) != len(pairs):
        raise ValueError("Duplicate JSON field")
    return data


def git(folder, *args):
    return subprocess.check_output(["git", "--no-optional-locks", "-C", folder, *args], text=True).strip()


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


def check_config(path):
    # Cargo reads ancestor and user configs in addition to --config. Only the
    # pinned workspace itself may provide compiler settings.
    try:
        import tomllib
    except ImportError as exc:
        raise ValueError("Checking external Cargo configuration requires Python 3.11+") from exc
    ordinary(path)
    with path.open("rb") as stream:
        config = tomllib.load(stream)
    # Target-specific linkers (including the upstream MSVC setup), job counts,
    # dependency mirrors and native dependencies do not select the Rust profile.
    if (set(config) & {"include", "patch", "paths"} or "release" in config.get("profile", {})
            or set(config.get("build", {})) & {"rustc", "rustc-wrapper", "rustc-workspace-wrapper",
                                               "rustflags", "target"}
            or any("rustflags" in item for item in config.get("target", {}).values())
            or any(compiler_override(name) or name.upper() in {"STABLE_GIT_COMMIT", "CARGO_BUILD_TARGET"}
                   for name in config.get("env", {}))):
        raise ValueError(f"Unexpected Cargo compiler or source override: {path}")


def check_build_options(workspace, config):
    for name, value in os.environ.items():
        if value and compiler_override(name):
            raise ValueError(f"Unexpected Cargo compiler override: {name}")
    home = workspace / (os.environ.get("CARGO_HOME") or Path.home() / ".cargo")
    for folder in [home, *(parent / ".cargo" for parent in workspace.parent.parents)]:
        for filename in ("config", "config.toml"):
            path = folder / filename
            if path.exists():
                check_config(path)
    if config:
        check_config(config)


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


def build(target_dir, profile, target, sha, config):
    workspace = ROOT / "codex_source" / "codex-rs"
    if profile == "release":
        check_build_options(workspace, config)
    env = dict(os.environ, STABLE_GIT_COMMIT=sha)
    if target:
        env["CARGO_BUILD_TARGET"] = target
    cargo = ["cargo"]
    if config:
        cargo.extend(["--config", str(config.resolve(strict=True))])

    def run(*args):
        return subprocess.check_output([*cargo, *args], cwd=workspace, env=env, encoding="utf-8")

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


def digest(path, machine=None):
    if not ordinary(path).st_size or (not WINDOWS and not os.access(path, os.X_OK)):
        raise ValueError(f"Missing executable contents or permissions: {path}")
    result = hashlib.sha256()
    with path.open("rb") as stream:
        if machine is not None:
            header = stream.read(64)
            offset = int.from_bytes(header[60:64], "little")
            if len(header) != 64 or header[:2] != b"MZ" or offset < 64:
                raise ValueError(f"Invalid Windows executable: {path}")
            stream.seek(offset)
            if stream.read(6) != b"PE\0\0" + machine.to_bytes(2, "little"):
                raise ValueError(f"Expected Windows PE machine 0x{machine:04x}: {path}")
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


def verify(runtime, machine=None):
    ordinary(runtime, directory=True)
    path = runtime / MANIFEST
    if not os.path.lexists(path):
        raise ValueError(f"Missing {path}. Use a complete codex-runtime generated by --build. "
                         "Move any existing unmanaged directory aside first.")
    ordinary(path)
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


def deploy(runtime, sources, data, previous, release, machine=None):
    # No existing files are moved until all bytes in the staged package match.
    with tempfile.TemporaryDirectory(prefix=".codex-stage-", dir=runtime.parent) as temp:
        stage = Path(temp) / "new"
        stage.mkdir()
        for name, source in sources.items():
            shutil.copy2(source, stage / name)
        (stage / MANIFEST).write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        staged = verify(stage, machine)
        if staged.data != data:
            raise ValueError("Staged runtime changed")
        if release:
            if pinned_sha() != data["source_sha"]:
                raise ValueError("The registered source changed during deployment")
        if previous is None:
            stage.rename(runtime)
            return staged
        if verify(runtime, machine) != previous:
            raise ValueError("Installed runtime changed during deployment")
        if previous.data == data:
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
            print(f"Runtime updated, previous files remain in {backup}", file=sys.stderr)
        return staged


def main():
    parser = argparse.ArgumentParser(description=__doc__)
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
    parser.add_argument("--stamp", type=Path, help="absolute manifest header path for --ensure-release")
    parser.add_argument("--arch", type=str.lower, choices=PE_MACHINES, help="AgentApp Windows target architecture")
    parser.add_argument("--target", default=os.environ.get("CARGO_BUILD_TARGET") or None, help="Rust target triple")
    args = parser.parse_args()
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
    if args.source_sha is not None and not SHA.fullmatch(args.source_sha.lower()):
        parser.error("--source-sha must be a full 40-character Git SHA")
    runtime = app_dir / "codex-runtime"
    if args.stamp:
        if not args.ensure_release or not args.stamp.is_absolute():
            parser.error("--stamp requires --ensure-release and an absolute header path")
        destination = args.stamp.resolve()
        if destination.is_relative_to(runtime) or destination == args.app.resolve():
            parser.error("--stamp must be separate from AgentApp and codex-runtime")
        if WINDOWS and not args.arch:
            parser.error("--stamp requires --arch on Windows")
    machine = PE_MACHINES.get(args.arch)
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
    if args.verify or reuse:
        data = previous.data if previous else None
    elif target_dir:
        if target_dir.resolve().is_relative_to(runtime):
            parser.error("The Cargo target directory must be outside the installed codex-runtime")
        sources, info = build(target_dir, args.profile or "release", args.target, sha, args.cargo_config)
        data = manifest(sources, sha, info)
    else:
        ordinary(args.from_dir, directory=True)
        sources = {name: args.from_dir / name for name in BINARIES}
        if release or os.path.lexists(args.from_dir / MANIFEST):
            data = verify(args.from_dir, machine).data
        else:
            if not args.source_sha:
                parser.error("Raw Debug executables require --source-sha")
            data = manifest(sources, sha, {"kind": "prebuilt", "profile": args.profile or "prebuilt",
                                           "target": args.target or "host"})
    if not data or not matches(data, sha, release, args.target, args.profile):
        raise ValueError(f"Runtime missing or inconsistent with the required profile, target or commit {sha}. "
                         "Deploy a complete codex-runtime generated by --build.")
    package = previous
    if not (args.verify or reuse):
        if args.ensure_release:
            app_dir.mkdir(parents=True, exist_ok=True)
        package = deploy(runtime, sources, data, previous, release, machine)
    if args.stamp:
        write_stamp(args.stamp, package)
    print(f"Verified {runtime} at {sha} ({data['build']['profile']}, {data['build']['target']})")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        sys.exit(f"Codex deployment failed: {error}")
