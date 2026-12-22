"""Run the offline Windows acceptance sequence from a clean, recursive checkout.

Use an absolute Python path with -I -B -S. The checkout is the one containing
this script. Supply a new --proof directory outside it and the same trusted
tool locations and distribution inputs as Setup.ps1. Nothing is fetched.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import subprocess
import sys


TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[1]
BUILD = ROOT / "AgentApp/build"


def absolute(value):
    path = Path(value)
    if not path.is_absolute():
        raise argparse.ArgumentTypeError(f"Expected absolute path: {path}")
    return path


def digest(file):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def checkout(args, proof):
    tools = runpy.run_path(str(ROOT / "AgentApp/Tools/Codex/build_tools.py"))
    tools["setup"](args, ROOT)
    git = tools["git"]
    modules = git(ROOT, "submodule", "status", "--recursive").splitlines()
    if not modules or any(line.startswith(("-", "+", "U")) for line in modules):
        raise ValueError("Initialize all submodules at their recorded revisions")
    recorded = {}
    for directory in (ROOT, ROOT / "Foundation", ROOT / "codex_source"):
        if not (directory / ".git").exists() or git(
                directory, "status", "--porcelain=v1", "--untracked-files=all",
                "--ignored=matching", "--ignore-submodules=none"):
            raise ValueError(f"Checkout is not clean at {directory}")
        recorded[str(directory)] = git(directory, "rev-parse", "HEAD")
    (proof / "checkout.json").write_text(json.dumps(dict(revisions=recorded, modules=modules), indent=2),
                                         encoding="utf-8")


def snapshot(proof, phase, prior=None):
    print(datetime.now(timezone.utc).isoformat(), "snapshot", phase, flush=True)
    files = {}
    for folder in (BUILD / "bin/Release", ROOT / "runtime/agent-tools"):
        if not folder.is_dir() or folder.resolve() != folder:
            raise ValueError(f"Missing or redirected deployment: {folder}")
        for file in folder.rglob("*"):
            info = file.lstat()
            if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                raise ValueError(f"Unexpected deployment link: {file}")
            if stat.S_ISREG(info.st_mode):
                key = file.relative_to(ROOT).as_posix()
                files[key] = dict(sha256=digest(file), bytes=info.st_size, modifiedNs=info.st_mtime_ns,
                                  volume=info.st_dev, identity=str(info.st_ino))
    destination = proof / (phase + "-files.json")
    destination.write_text(json.dumps(files, sort_keys=True), encoding="utf-8")
    if prior is not None:
        changes = sorted(k for k in files.keys() | prior.keys() if files.get(k) != prior.get(k))
        if changes:
            raise ValueError(f"Deployment changed at {phase}: {changes[:10]}. See {destination}")
    return files


def check_primary(source):
    runtime = BUILD / "bin/Release/codex-runtime"
    expected = {p.name: digest(p) for p in source.iterdir() if p.is_file()}
    if "manifest.json" not in expected or expected != {p.name: digest(p) for p in runtime.iterdir() if p.is_file()}:
        raise ValueError("The installed runtime does not match the selected -ReleasePackage")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("proof", "powershell", "git", "cmake", "qt", "packages", "release-package", "alternate"):
        parser.add_argument("--" + name, required=True, type=absolute)
    parser.add_argument("--foundation-sha256", required=True)
    parser.add_argument("--android-jar", type=absolute, help="Authorized Android platform JAR")
    parser.add_argument("--android-jar-sha256")
    for extra in ("visual-studio", "ninja", "platform-root", "foundation-deps", "rea-source", "backend-source"):
        parser.add_argument("--" + extra, type=absolute)
    parser.add_argument("--arch", choices=("arm64", "x64"), required=True)
    parser.add_argument("--with-llvm", action="store_true")
    args = parser.parse_args()
    if os.name != "nt" or not sys.flags.isolated or sys.flags.optimize:
        parser.error("Use Windows Python -I -B -S with assertions enabled")
    if bool(args.android_jar) != bool(args.android_jar_sha256):
        parser.error("Provide both --android-jar and --android-jar-sha256")
    proof = args.proof
    if proof.resolve().is_relative_to(ROOT) or proof.exists():
        parser.error("--proof must be a new directory outside the checkout")
    if any(os.path.lexists(ROOT / folder) for folder in
           ("AgentApp/build", "runtime", "build-tools", "Foundation/Bin", "codex_source/codex-rs/target")):
        parser.error("Expected a checkout without builds, dependencies or runtimes")
    proof.mkdir(parents=True)
    temp = proof / "scratch"
    temp.mkdir()
    env = dict(os.environ, TEMP=str(temp), TMP=str(temp), TMPDIR=str(temp))

    def run(label, *cmd):
        start = datetime.now(timezone.utc)
        log = proof / (label + ".log")
        print(start.isoformat(), label, flush=True)
        with log.open("xb") as output:
            result = subprocess.run(cmd, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                    stdout=output, stderr=subprocess.STDOUT)
        record = dict(name=label, command=list(map(str, cmd)), exit=result.returncode, sha256=digest(log),
                      start=start.isoformat(), end=datetime.now(timezone.utc).isoformat())
        with (proof / "runs.jsonl").open("a", encoding="utf-8") as stream:
            print(json.dumps(record, ensure_ascii=False), file=stream)
        if result.returncode:
            raise ValueError(f"{label} failed ({result.returncode}). See {log}")
        return log

    checkout(args, proof)
    setup = [args.powershell, "-NoProfile", "-NonInteractive", "-File", ROOT / "Setup.ps1",
             "-Arch", args.arch, "-BuildDir", BUILD, "-Packages", args.packages,
             "-Python", sys.executable, "-Git", args.git, "-CMake", args.cmake, "-Qt", args.qt,
             "-ReleasePackage", args.release_package, "-TestCodexAlternate", args.alternate,
             "-FoundationSha256", args.foundation_sha256]
    if args.with_llvm:
        setup.append("-WithLLVM")
    if args.android_jar:
        setup.extend(["-AndroidJar", args.android_jar, "-AndroidJarSha256", args.android_jar_sha256])
    for name, value in (("VisualStudio", args.visual_studio), ("Ninja", args.ninja),
                        ("PlatformRoot", args.platform_root), ("FoundationDeps", args.foundation_deps),
                        ("ReaSource", args.rea_source), ("BackendSource", args.backend_source)):
        if value:
            setup.extend(["-" + name, value])
    first = None
    for name in ("Check", "Prepare", "Build", "Incremental", "Installed"):
        mode = {"Incremental": "Build", "Installed": "Check"}.get(name, name)
        run(name.lower(), *setup, "-Mode", mode)
        if name in ("Build", "Incremental"):
            check_primary(args.release_package)
            first = snapshot(proof, name.lower(), first)

    ctest = args.cmake.with_name("ctest.exe")
    audit = [sys.executable, "-I", "-B", "-S", TESTS / "CheckWindowsRelease.py",
             "--ctest", ctest, "--build", BUILD]
    common = [ctest, "--test-dir", BUILD, "-C", "Release"]
    plan = json.loads(run("plan", *common, "--show-only=json-v1").read_bytes())["tests"]
    run("registration", *audit)
    flags = ["--no-tests=error", "-j", "4", "--output-on-failure", "--output-junit"]
    run("smoke", *common, "-R", r"^Agent\.(Desktop\.RealClient|Execution\.NativeAppServer)$",
        *flags, proof / "smoke.xml")
    snapshot(proof, "smoke", first)
    report = proof / "all.xml"
    try:
        run("all", *common, *flags, report)
    finally:
        last = BUILD / "Testing/Temporary/LastTest.log"
        if last.is_file():
            shutil.copyfile(last, proof / last.name)
        pictures = BUILD / "Tests/UiReplayView/Release/evidence"
        if pictures.is_dir():
            shutil.copytree(pictures, proof / "ui")
    run("audit", *audit, "--junit", report)
    snapshot(proof, "all", first)
    scratches = [temp]
    for row in plan:
        cmd = row["command"]
        if "--scratch" in cmd:
            scratches.append(Path(cmd[cmd.index("--scratch") + 1]))
        elif row["name"] == "Agent.Execution.ProfileExit":
            scratches.append(Path(cmd[-1]))
    leftover = []
    for folder in scratches:
        if folder != temp and not folder.resolve().is_relative_to(BUILD / "Tests"):
            raise ValueError(f"Unexpected scratch location: {folder}")
        if folder.is_dir():
            for path in folder.iterdir():
                if path == pictures:
                    continue
                if folder == temp and path.name.startswith("MSBuildTemp") and path.is_dir() and not any(path.iterdir()):
                    path.rmdir()
                else:
                    leftover.append(str(path))
    (proof / "residue.json").write_text(json.dumps(leftover, indent=2), encoding="utf-8")
    if leftover:
        raise ValueError(f"Temporary files remain. See {proof / 'residue.json'}")
    if not all((proof / "ui" / name).is_file() for name in ("queue.png", "immediate-narrow.png")):
        raise ValueError("Expected wide and narrow UI evidence")
    print(f"Passed. See {proof}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(str(exc))
