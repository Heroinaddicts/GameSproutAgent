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


ROOT = Path(__file__).resolve().parents[3]
MANIFEST = "manifest.json"
SCHEMA = "agentapp-codex-runtime-v1"
HELPERS = ("codex-code-mode-host", "codex-exec-server", "codex-command-runner", "codex-windows-sandbox-setup")
WINDOWS = os.name == "nt"


def git(folder, *args):
    return subprocess.check_output(["git", "--no-optional-locks", "-C", folder, *args], text=True).strip()


def pinned_sha():
    entry = git(ROOT, "ls-tree", "HEAD", "--", "codex_source").split()
    if len(entry) != 4 or entry[:2] != ["160000", "commit"] or entry[3] != "codex_source":
        raise ValueError("HEAD does not register codex_source as a submodule")
    return entry[2]


def check_source(source, sha):
    if (Path(git(source, "rev-parse", "--show-toplevel")).resolve() != source.resolve()
            or git(source, "rev-parse", "HEAD") != sha):
        raise ValueError("codex_source is not checked out at the registered commit " + sha)
    if git(source, "status", "--porcelain", "--untracked-files=normal"):
        raise ValueError("codex_source has local changes")


def binaries():
    return [name + ".exe" for name in ("codex", *HELPERS)] if WINDOWS else ["codex"]


def build(target_dir, profile, sha):
    source = ROOT / "codex_source"
    workspace = source / "codex-rs"
    check_source(source, sha)
    command = ["cargo", "build", "--locked", "--target-dir", target_dir.resolve(),
               "--profile", profile, "--message-format=json-render-diagnostics"]
    metadata = json.loads(subprocess.check_output(
        ["cargo", "metadata", "--locked", "--no-deps", "--format-version=1"], cwd=workspace))
    owners = {target["name"]: package["name"] for package in metadata["packages"]
              for target in package["targets"] if "bin" in target["kind"]}
    expected = binaries()
    targets = [Path(filename).stem for filename in expected]
    for name in targets:
        if name not in owners:
            raise ValueError(f"No Cargo binary target named {name}")
        command.extend(["--bin", name])
    for package in sorted({owners[name] for name in targets}):
        command.extend(["--package", package])

    # Use Cargo's actual artifacts, including custom target triples and profiles.
    messages = subprocess.check_output(command, cwd=workspace, encoding="utf-8")
    artifacts = {}
    for line in messages.splitlines():
        record = json.loads(line)
        if record.get("reason") == "compiler-artifact" and record.get("executable"):
            path = Path(record["executable"])
            artifacts[path.name] = path
    check_source(source, sha)
    if not set(expected) <= artifacts.keys():
        raise ValueError("Cargo did not produce all required executables")
    return {name: artifacts[name] for name in expected}


def ordinary(path, directory=False):
    info = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    if not kind(info.st_mode) or (WINDOWS and info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise ValueError(f"Unexpected file type or link: {path}")
    return info


def digest(path):
    if not ordinary(path).st_size or (not WINDOWS and not os.access(path, os.X_OK)):
        raise ValueError(f"Missing executable contents or permissions: {path}")
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def verify(runtime, expected_sha=None):
    ordinary(runtime, directory=True)
    manifest = runtime / MANIFEST
    ordinary(manifest)
    data = json.loads(manifest.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema") != SCHEMA or not isinstance(data.get("files"), dict):
        raise ValueError(f"Invalid runtime manifest: {manifest}")
    sha = data.get("source_sha")
    if not isinstance(sha, str) or not re.fullmatch("[0-9a-f]{40}", sha) or (expected_sha and sha != expected_sha):
        raise ValueError(f"Unexpected source SHA in {manifest}")
    files = data["files"]
    names = set(binaries())
    if set(files) != names or {file.name for file in runtime.iterdir()} != names | {MANIFEST}:
        raise ValueError(f"Incomplete runtime or unrelated files in {runtime}")
    for name in names:
        if digest(runtime / name) != files[name]:
            raise ValueError(f"SHA-256 mismatch: {name}")
    return data


def deploy(runtime, sources, sha):
    data = {"schema": SCHEMA, "source_sha": sha, "files": {name: digest(path) for name, path in sources.items()}}
    exists = os.path.lexists(runtime)
    if exists and verify(runtime) == data:
        return
    # Stage on the destination volume. Leave unmanaged or damaged installations untouched.
    with tempfile.TemporaryDirectory(prefix=".codex-stage-", dir=runtime.parent) as temp:
        stage = Path(temp) / "new"
        stage.mkdir()
        for name, source in sources.items():
            shutil.copy2(source, stage / name)
        (stage / MANIFEST).write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        verify(stage, sha)
        if not exists:
            stage.rename(runtime)
            return
        backup = Path(temp + ".previous")
        runtime.rename(backup)
        try:
            stage.rename(runtime)
        except OSError:
            backup.rename(runtime)
            raise
        for name in verify(backup)["files"]:
            (backup / name).unlink()
        (backup / MANIFEST).unlink()
        backup.rmdir()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True, help="existing AgentApp executable")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--build", type=Path, metavar="TARGET_DIR", help="build in a dedicated Cargo target directory")
    mode.add_argument("--from-dir", type=Path, help="deploy prebuilt executables without Cargo")
    mode.add_argument("--verify", action="store_true", help="check the installed runtime offline")
    parser.add_argument("--source-sha", help="full expected Git SHA, required with --from-dir")
    parser.add_argument("--profile", default="release", help="Cargo profile for --build (default: release)")
    args = parser.parse_args()
    ordinary(args.app)
    runtime = args.app.resolve().parent / "codex-runtime"
    if args.from_dir and not args.source_sha:
        parser.error("--from-dir requires --source-sha from the build producer")
    sha = args.source_sha.lower() if args.source_sha else pinned_sha()
    if not re.fullmatch("[0-9a-f]{40}", sha):
        parser.error("--source-sha must be a full 40-character Git SHA")
    if args.build:
        if args.source_sha and sha != pinned_sha():
            parser.error("--build requires the commit registered in the parent repository")
        deploy(runtime, build(args.build, args.profile, sha), sha)
    elif args.from_dir:
        ordinary(args.from_dir, directory=True)
        deploy(runtime, {name: args.from_dir / name for name in binaries()}, sha)
    verify(runtime, sha)
    print(f"Verified {runtime} at {sha}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Codex deployment failed: {error}")
