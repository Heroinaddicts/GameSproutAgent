"""Audit the Windows Release registration, then optionally its completed CTest JUnit."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import xml.etree.ElementTree as ET


# This inventory must stay independent of the CMake options that register tests.
REQUIRED = frozenset("""
Agent.FoundationLifecycle
Agent.Plugins.Lifecycle
Agent.Plugins.Rollback
Agent.Plugins.ApiMismatch
Agent.Plugins.AbiMismatch
Agent.Execution.CodexTransport
Agent.Execution.CodexExecutable
Agent.Execution.ProfileExit
Agent.Execution.NativeHistoryContract
Agent.Execution.NativeAppServer
Agent.Execution.NativeBoard
Agent.Execution.NativeGoals
Agent.Execution.NativeHooks
Agent.Execution.NativeEngineering
Agent.Execution.NativeRea
Agent.Execution.McpIdentity
Agent.Desktop.Project
Agent.Desktop.ModelSettings
Agent.Desktop.Session
Agent.Desktop.UiReplay
Agent.Desktop.PerformanceReplay
Agent.Desktop.RealClient
Agent.Tools.EngineeringSkills
Agent.Tools.DotNetCpp
Agent.Tools.AssetWeb
Agent.Tools.Rea
Agent.Tools.ReaCollections
Agent.Tools.ReaManaged
Agent.Tools.ReaEvidence
Agent.Tools.ReaCapacity
Agent.Tools.ReaService
Agent.Tools.ReaProof
Agent.Tools.ReaBatch
Agent.Tools.Web25
Agent.Tools.Assets25
Agent.Tools.Platforms25
Agent.Tools.ChromiumDeployment
Agent.Tests.HostIsolation
Agent.Tests.CodexDeployment
Agent.Tests.EngineeringDeployment
Agent.Tests.WindowsReleaseContract
Agent.Tests.ReleaseRuntime
Agent.Tests.ReleaseHost
""".split())
HOST = "Agent.Tests.ReleaseHost"
ALTERNATE = "AGENTAPP_TEST_CODEX_ALTERNATE"
MAPPED = "Agent.Desktop.MappedProject"


def check_names(stage, names, expected):
    counts = Counter(names)
    missing = sorted(expected - counts.keys())
    extra = sorted(counts.keys() - expected)
    repeated = sorted(name for name, n in counts.items() if n > 1)
    if missing or extra or repeated:
        raise ValueError(f"{stage}: missing={missing} extra={extra} repeated={repeated}")


def check_plan(tests, cache):
    tests = list(tests)
    expected = set(REQUIRED)
    if cache.get("AGENTAPP_TEST_MAPPED_PARENT"):
        expected.add(MAPPED)
    check_names("Registration", (row["name"] for row in tests), expected)
    alternate = Path(cache.get(ALTERNATE, ""))
    if not alternate.is_absolute():
        raise ValueError(f"{ALTERNATE} is required for Windows Release acceptance (Setup.ps1 -TestCodexAlternate)")
    options = {"Agent.Tools.EngineeringSkills": "--require-tools",
               "Agent.Tests.CodexDeployment": "--verifier"}
    for row in tests:
        name, cmd = row["name"], row.get("command")
        if not cmd or cmd[0] == "NOT_AVAILABLE":
            raise ValueError(f"{name} has no Release command")
        if any(p["name"] == "DISABLED" and p["value"] for p in row.get("properties", [])):
            raise ValueError(f"{name} is disabled")
        if name in options and options[name] not in cmd:
            raise ValueError(f"{name} requires {options[name]}")
        if name == HOST:
            if cmd.count("--alternate") != 1 or any(arg.startswith("--alternate=") for arg in cmd):
                raise ValueError(f"{HOST} requires exactly one --alternate")
            i = cmd.index("--alternate") + 1
            if i == len(cmd) or Path(cmd[i]) != alternate:
                raise ValueError(f"{HOST} --alternate does not match {ALTERNATE}")
    return expected


def package_receipt(original, alternate):
    def manifest(folder):
        raw = (folder / "manifest.json").read_bytes()
        data = json.loads(raw)
        if data["build"]["profile"] != "release" or data["build"]["kind"] != "cargo":
            raise ValueError(f"Expected a Cargo Release package at {folder}")
        # Validate both sets of bytes on each audit, including when a previously
        # recorded JUnit file is being checked after the build has been moved.
        files = data["files"]
        if not files or set(p.name for p in folder.iterdir()) != {*files, "manifest.json"}:
            raise ValueError(f"Incomplete or unexpected runtime contents at {folder}")
        for name, expected in files.items():
            program = folder / name
            if not program.is_file() or program.is_symlink():
                raise ValueError(f"Not a local program: {program}")
            with program.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                    raise ValueError(f"Runtime digest mismatch: {program}")
        return data, hashlib.sha256(raw).hexdigest()

    first, accepted = manifest(original)
    second, rejected = manifest(alternate)
    if (first["source_sha"] != second["source_sha"] or first["build"]["target"] != second["build"]["target"]
            or set(first["files"]) != set(second["files"]) or first["files"] == second["files"]):
        raise ValueError("Expected two same-commit, same-target packages with distinct program digests")
    return dict(source=first["source_sha"], original=accepted, rejected=rejected)


def check_execution(suite, expected, receipt):
    if suite.tag != "testsuite":
        raise ValueError("Expected the CTest JUnit testsuite")
    cases = suite.findall("testcase")
    check_names("Execution", (case.attrib["name"] for case in cases), expected)
    for case in cases:
        if (case.get("status") != "run" or case.get("result") in ("skipped", "suppressed")
                or any(case.find(tag) is not None for tag in ("failure", "error", "skipped"))):
            raise ValueError(f"{case.get('name')} did not pass")
        if case.get("name") == HOST:
            line = case.findtext("system-out", "").partition("\n")[0]
            if not line or json.loads(line) != receipt:
                raise ValueError("ReleaseHost did not verify this pair of runtime packages")
    if (suite.get("tests") != str(len(expected)) or suite.get("errors", "0") != "0"
            or any(suite.get(k) != "0" for k in ("disabled", "skipped", "failures"))):
        raise ValueError("JUnit totals do not represent a complete successful run")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--ctest", type=Path)
    parser.add_argument("--junit", type=Path)
    args = parser.parse_args()
    if not args.build.is_absolute():
        parser.error("--build must be an absolute path")
    cache = {}
    for line in (args.build / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        if line and not line.startswith(("#", "//")) and "=" in line:
            key, value = line.split("=", 1)
            cache[key.split(":", 1)[0]] = value
    if cache.get("BUILD_TESTING", "").upper() not in {"1", "ON", "YES", "TRUE"}:
        raise ValueError("BUILD_TESTING must be enabled")
    ctest = args.ctest or Path(cache["CMAKE_CTEST_COMMAND"])
    if not ctest.is_absolute() or not ctest.is_file():
        parser.error("Provide an absolute path to ctest.exe")
    raw = subprocess.check_output([ctest, "--test-dir", args.build, "-C", "Release", "--show-only=json-v1"])
    tests = json.loads(raw)["tests"]
    expected = check_plan(tests, cache)
    host = next(row["command"] for row in tests if row["name"] == HOST)
    if host.count("--app") != 1 or host[-1] == "--app":
        raise ValueError(f"{HOST} requires an installed application")
    app = Path(host[host.index("--app") + 1])
    if not app.is_absolute() or not app.is_file():
        raise ValueError(f"Missing Release application at {app}")
    receipt = package_receipt(app.parent / "codex-runtime", Path(cache[ALTERNATE]))
    print(f"Windows Release registration verified: {len(REQUIRED)} required, {len(expected)} total")
    print(f"Optional {MAPPED}: " + ("registered" if MAPPED in expected else "not configured"))
    if args.junit:
        check_execution(ET.parse(args.junit).getroot(), expected, receipt)
        print(f"Windows Release JUnit verified: {len(expected)} passed, zero skipped or disabled")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, ET.ParseError, subprocess.CalledProcessError) as exc:
        sys.exit(f"Windows Release audit failed: {exc}")
