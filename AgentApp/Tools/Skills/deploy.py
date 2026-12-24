"""Stage the application's native Codex skill tree beside the launcher."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import runpy
import sys
import tempfile


SOURCE = Path(__file__).absolute().parent
MANIFEST = "manifest.json"
SKILLS = {
    "asset-engineering": ("asset.py", "platforms.py", "check_hook.py"),
    "cpp-engineering": ("cpp.py",),
    "dotnet-engineering": ("dotnet.py", "rebuild.py", "native.py", "backend.py", "ReaRuntime.def", "host_tools.py",
                           "evidence.py", "multi.py", "batch.py", "rea_mcp.py", "rea_mcp.mjs"),
    "web-engineering": ("web.py", "rea_web.py"),
}


def direct(path):
    info = path.lstat()
    if (stat.S_ISLNK(info.st_mode) or
            getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise ValueError(f"Links are not allowed in the application skills package: {path}")
    return info


def read(path):
    before = direct(path)
    if not stat.S_ISREG(before.st_mode) or before.st_nlink != 1:
        raise ValueError(f"Not a standalone regular file: {path}")
    with path.open("rb") as stream:
        if not os.path.samestat(before, os.fstat(stream.fileno())):
            raise ValueError(f"File replaced before reading: {path}")
        data = stream.read()
    after = direct(path)
    if (not os.path.samestat(before, after) or after.st_nlink != 1 or after.st_mtime_ns != before.st_mtime_ns
            or len(data) != before.st_size or not data.strip()):
        raise ValueError(f"Empty or changed file: {path}")
    return data


def inventory(root, *, source=False, installed_stamp=None, tools=None):
    """Read only declared inputs. The installed catalog must contain exactly those files."""
    def check(folder, names):
        if not stat.S_ISDIR(direct(folder).st_mode):
            raise ValueError(f"Expected a directory: {folder}")
        if not source and {path.name for path in folder.iterdir()} != names:
            raise ValueError(f"Unexpected or missing skill resources: {folder}")
        if source and folder.name == "scripts":
            actual = {path.name for path in folder.iterdir() if path.suffix in (".py", ".mjs", ".def")}
            if actual != names:
                raise ValueError(f"Unexpected or missing skill scripts: {sorted(actual ^ names)}")

    check(root, set(SKILLS) | {MANIFEST})
    # A CMake rebuild can add scripts. Before replacing a deployed package,
    # validate the exact file set authenticated by that build's own stamp.
    # Never take a path from a manifest, and always stage the full source set.
    recorded = None
    if not source:
        manifest = read(root / MANIFEST)
        if installed_stamp:
            anchor(installed_stamp, manifest, verify=True)
        catalog = json.loads(manifest)
        if not isinstance(catalog, dict) or not isinstance(catalog.get("files"), dict):
            raise ValueError(f"Invalid skill manifest: {root}")
        if installed_stamp:
            recorded = catalog["files"]
        tools = catalog.get("toolchain")
    files = {}
    for name, scripts in SKILLS.items():
        check(root / name, {"SKILL.md", "scripts"})
        if recorded is not None:
            scripts = tuple(s for s in scripts if f"{name}/scripts/{s}" in recorded)
        check(root / name / "scripts", set(scripts))
        files[f"{name}/SKILL.md"] = read(root / name / "SKILL.md")
        for script in scripts:
            relative = f"{name}/scripts/{script}"
            files[relative] = read(root / relative)
    hashes = {key: hashlib.sha256(data).hexdigest() for key, data in files.items()}
    data = {"schema": "agentapp-skills-v1", "files": hashes}
    if os.name == "nt":
        if not tools:
            raise ValueError("Missing verified Windows tool selection")
        data["toolchain"] = tools
    files[MANIFEST] = json.dumps(data, sort_keys=True).encode("utf-8")
    if not source and read(root / MANIFEST) != files[MANIFEST]:
        raise ValueError(f"Unexpected or modified content in {root}; leaving it untouched")
    return files


def deploy(app, package, verify, stamp):
    if not app.is_absolute() or ".." in app.parts:
        raise ValueError("--app must be an absolute launcher path")
    base = app.parent
    if base.name == "MacOS" and base.parent.name == "Contents" and base.parents[1].suffix == ".app":
        base = base.parent / "Resources"
    target = base / "AgentSkills"
    exists = os.path.lexists(target)
    if exists and inventory(target, installed_stamp=None if verify else stamp) == package:
        return target
    if verify:
        raise ValueError(f"Missing or out-of-date skills package: {target}")
    base.mkdir(parents=True, exist_ok=True)
    if not stat.S_ISDIR(direct(base).st_mode):
        raise ValueError(f"Expected a deployment directory: {base}")
    # Publish a complete, checked tree. A failed copy never alters an existing installation.
    with tempfile.TemporaryDirectory(prefix=".skills-", dir=base) as scratch:
        stage = Path(scratch) / "AgentSkills"
        for relative, data in package.items():
            output = stage / relative
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_bytes(data)
        if inventory(stage) != package:
            raise ValueError("Skill files changed while packaging")
        previous = Path(scratch) / "previous"
        if exists:
            target.rename(previous)
        try:
            stage.rename(target)
        except OSError:
            if exists:
                previous.rename(target)
            raise
    return target


def anchor(path, manifest, verify):
    digest = hashlib.sha256(manifest).hexdigest()
    header = f'#pragma once\n#define AGENTAPP_SKILLS_MANIFEST_SHA256 "{digest}"\n'.encode("ascii")
    if os.path.lexists(path) and read(path) == header:
        return
    if verify:
        raise ValueError(f"Missing or out-of-date skill manifest header: {path}")
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        stream.write(header)
    try:
        os.replace(stream.name, path)
    finally:
        Path(stream.name).unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True, help="Absolute launcher path (may be pre-link)")
    parser.add_argument("--stamp", type=Path, help="Absolute build path of AgentSkillsManifest.h")
    parser.add_argument("--tools", type=Path, help="Absolute preparation record named by SHA-256")
    parser.add_argument("--verify", action="store_true", help="Compare the installation to the source without writing")
    args = parser.parse_args()
    try:
        if args.stamp and (not args.stamp.is_absolute() or ".." in args.stamp.parts
                           or args.stamp.name != "AgentSkillsManifest.h"):
            raise ValueError("--stamp must be an absolute path to AgentSkillsManifest.h")
        tools = None
        if os.name == "nt":
            if args.tools:
                if not args.tools.is_absolute() or args.tools.resolve(strict=True) != args.tools:
                    raise ValueError("Expected a direct, absolute tool selection path")
                payload = read(args.tools)
                if args.tools.name != hashlib.sha256(payload).hexdigest() + ".json":
                    raise ValueError("Changed Windows tool selection. Run Setup.ps1 again")
                tools = json.loads(payload)
                # Direct VS/CMake builds must recheck the actual SDK and
                # platform files, even without a fresh Setup invocation.
                helper = runpy.run_path(str(SOURCE / "dotnet-engineering/scripts/host_tools.py"))
                helper["verify"](tools, tools["files"])
            elif args.verify and args.stamp:
                manifest = read(args.app.parent / "AgentSkills" / MANIFEST)
                anchor(args.stamp, manifest, True)
                tools = json.loads(manifest)["toolchain"]
            else:
                raise ValueError("Specify the verified Windows tool selection from Setup.ps1")
            python = tools["files"]["python"]
            if (Path(python["path"]) != Path(sys.executable) or
                    python["sha256"] != hashlib.sha256(Path(sys.executable).read_bytes()).hexdigest()):
                raise ValueError("Windows skill interpreter differs from Setup.ps1")
        package = inventory(SOURCE, source=True, tools=tools)
        target = deploy(args.app, package, args.verify, args.stamp)
        if args.stamp:
            anchor(args.stamp, package[MANIFEST], args.verify)
        print("Verified skills package:", target)
    except (ValueError, OSError, KeyError, TypeError) as exc:
        parser.exit(1, f"Skill deployment failed: {exc}\n")
