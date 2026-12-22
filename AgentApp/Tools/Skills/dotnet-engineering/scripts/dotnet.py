"""Windows .NET project checks. Run with an approved Python 3.11+ in isolated mode."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import stat
import subprocess
import sys
import sysconfig
import tempfile
import winreg


def machine(key, name):
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows" + key,
                        0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as handle:
        value, kind = winreg.QueryValueEx(handle, name)
    if kind != winreg.REG_SZ or not Path(value).is_absolute():
        raise ValueError(f"Invalid machine directory: {name}")
    return Path(value).resolve(strict=True)


PF = machine(r"\CurrentVersion", "ProgramFilesDir")
X86 = machine(r"\CurrentVersion", "ProgramFilesDir (x86)")
WINDOWS = machine(r" NT\CurrentVersion", "SystemRoot")
HOST = {"win-arm64": "arm64", "win-amd64": "amd64", "win32": ""}[sysconfig.get_platform()]
ROOT = Path.cwd().resolve()
DOTNET = PF / "dotnet"
# This skill can also be run without the installer. Only trust the two
# pinned reference packages, including after a deployment has been moved.
STANDARD_PACKAGES = {
    "netstandard.library.2.0.3.nupkg": "3eb87644f79bcffb3c0331dbdac3c7837265f2cdf58a7bfd93e431776f77c9ba",
    "microsoft.netcore.platforms.1.1.0.nupkg": "15e338d24b5c39b4099389cc612841eb51ff13c07bb4829f97d39b27420e7023",
}


def reference_feed():
    skills = Path(__file__).resolve().parents[2]
    feed = skills.parent / "EngineeringTools/nuget"
    result = dict(path=str(feed), ready=False, packages=list(STANDARD_PACKAGES))
    try:
        if skills.name != "AgentSkills" or not feed.exists():
            return dict(result, reason="not installed")
        if (feed.resolve(strict=True) != feed or set(p.name for p in feed.iterdir()) != STANDARD_PACKAGES.keys()):
            return dict(result, reason="unexpected feed layout")
        for name, expected in STANDARD_PACKAGES.items():
            path = feed / name
            info = path.lstat()
            if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                    or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                return dict(result, reason="invalid package file")
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                    return dict(result, reason="package SHA-256 mismatch")
    except OSError:
        return dict(result, reason="unreadable feed")
    return dict(result, ready=True)


def installed(*paths):
    for path in paths:
        if path.is_file() and any(path.resolve().is_relative_to(base) for base in (PF, X86)):
            return str(path.resolve())
    return None


def inventory():
    vs = sorted(PF.glob("Microsoft Visual Studio/*/*/MSBuild/Current/Bin"), reverse=True)
    sdks = {}
    for sdk in sorted((DOTNET / "sdk").glob("*")):
        if sdk.is_dir() and re.fullmatch(r"\d+\.\d+\.\d+[-.\w]*", sdk.name):
            sdks[sdk.name] = {
                "msbuild": installed(sdk / "MSBuild.dll"),
                "roslyn": installed(sdk / "Roslyn/bincore/csc.dll"),
                "nuget": installed(sdk / "NuGet.CommandLine.XPlat.dll"),
                "vstest": installed(sdk / "vstest.console.dll"),
                "apiCompat": installed(*sdk.glob("Sdks/Microsoft.NET.Sdk/tools/net*.*/Microsoft.DotNet.ApiCompat.Task.dll")),
            }
    refs = X86 / "Reference Assemblies/Microsoft/Framework/.NETFramework"
    return {
        "host": HOST, "dotnet": installed(DOTNET / "dotnet.exe"), "sdks": sdks,
        "netstandard20Feed": reference_feed(),
        "referencePacks": sorted(str(p) for p in (DOTNET / "packs").glob("*.Ref/*/ref/*") if any(p.glob("*.dll"))),
        "frameworkPacks": sorted(str(p.parent) for p in refs.glob("v*/mscorlib.dll") if p.is_file()),
        "msbuild": installed(*(p / HOST / "MSBuild.exe" for p in vs)),
        "frameworkRoslyn": installed(*(p / "Roslyn/csc.exe" for p in vs)),
        "frameworkVstest": installed(*(p.parents[2] / "Common7/IDE/Extensions/TestPlatform" / name
                                       for p in vs for name in (f"vstest.console.{HOST}.exe", "vstest.console.exe"))),
    }


def local(value, *, new=False):
    path = Path(value)
    if path.anchor or ".." in path.parts or ":" in str(path):
        raise ValueError("Use a workspace-relative path")
    path = ROOT / path
    if path.resolve(strict=not new) != path or any(c in str(path) for c in ';,%$"'):
        raise ValueError("Path is outside the workspace or ambiguous to MSBuild")
    return path


def need(tool, name):
    if not tool:
        raise ValueError(f"Missing {name}. Check probe for installed SDKs and targeting packs")
    return tool


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("action", choices=("probe", "restore", "build", "dependencies", "api", "msbuild", "vstest", "framework-test"))
    parser.add_argument("project", nargs="?")
    parser.add_argument("--config", choices=("Debug", "Release"), default="Release")
    parser.add_argument("--feed", help="Local folder of approved .nupkg files")
    parser.add_argument("--baseline", help="Existing reference package for api")
    parser.add_argument("--sarif", action="store_true", help="Roslyn diagnostics for one C# project")
    args = parser.parse_args()
    found = inventory()
    action = args.action
    if action == "probe":
        print(json.dumps(found, indent=2))
        return 0
    if not args.project:
        parser.error("supply a specific project or test assembly")
    target = local(args.project)
    tests = action in ("vstest", "framework-test")
    suffixes = {".dll"} if tests else {".csproj", ".vbproj", ".fsproj", ".sln", ".slnx"}
    if not target.is_file() or target.suffix.lower() not in suffixes:
        parser.error("unsupported project type or test assembly")
    if (args.feed and action != "restore") or (bool(args.baseline) != (action == "api")):
        parser.error("--feed is for restore, --baseline is required only for api")
    if args.sarif and (action != "build" or target.suffix.lower() != ".csproj"):
        parser.error("--sarif requires a single C# build")
    with tempfile.TemporaryDirectory(prefix="dotnet-check-") as temp:
        home = Path(temp)
        work = local("obj/agentapp-dotnet", new=True)
        work.mkdir(parents=True, exist_ok=True)
        env = dict(SystemRoot=str(WINDOWS), WINDIR=str(WINDOWS), ProgramFiles=str(PF), ProgramW6432=str(PF),
                   PATH=f"{DOTNET};{WINDOWS / 'System32'}", DOTNET_ROOT=str(DOTNET),
                   TEMP=temp, TMP=temp, USERPROFILE=temp, HOME=temp, APPDATA=temp, LOCALAPPDATA=temp,
                   DOTNET_CLI_HOME=temp, DOTNET_NOLOGO="1", DOTNET_CLI_TELEMETRY_OPTOUT="1",
                   DOTNET_GENERATE_ASPNET_CERTIFICATE="false", DOTNET_CLI_WORKLOAD_UPDATE_NOTIFY_DISABLE="1",
                   NUGET_PACKAGES=str(local("obj/agentapp-dotnet/packages", new=True)),
                   NUGET_CERT_REVOCATION_MODE="offline", NUGET_XMLDOC_MODE="skip",
                   MSBUILDDISABLENODEREUSE="1", MSBUILDUSESERVER="0", VSCMD_SKIP_SENDTELEMETRY="1")
        env["ProgramFiles(x86)"] = str(X86)
        flags = ["-p:UseSharedCompilation=false", "-p:NuGetAudit=false", "-nr:false", "-noAutoResponse"]
        if action == "msbuild":
            cmd = [need(found["msbuild"], "Visual Studio MSBuild"), target, "-t:Build",
                   "-p:Configuration=" + args.config, *flags]
        elif action == "framework-test":
            cmd = [need(found["frameworkVstest"], "Visual Studio Test Platform"), target]
        else:
            dotnet = need(found["dotnet"], "machine .NET SDK")
            need(found["sdks"], ".NET SDK")
            if action == "restore":
                packages = found["netstandard20Feed"]
                feeds = []
                if packages["ready"]:
                    feeds.append(Path(packages["path"]))
                elif packages["reason"] != "not installed":
                    raise ValueError("Invalid EngineeringTools/nuget: " + packages["reason"])
                if args.feed:
                    feed = local(args.feed)
                    if not feed.is_dir():
                        parser.error("--feed must be a local directory")
                    feeds.append(feed)
                if not feeds:
                    feeds.append(home / "empty-feed")
                    feeds[0].mkdir()
                config = home / "isolated.config"
                config.write_text("<configuration><packageSources><clear/></packageSources></configuration>", encoding="utf-8")
                cmd = [dotnet, "restore", target, "--configfile", config,
                       "-p:RestoreAdditionalProjectSources=", "-p:RestoreFallbackFolders=",
                       "-p:RestoreAdditionalProjectFallbackFolders=", *flags]
                for feed in feeds:
                    cmd.extend(["--source", feed])
            elif action == "dependencies":
                cmd = [dotnet, "list", target, "package", "--no-restore", "--include-transitive", "--format", "json"]
            elif action == "vstest":
                cmd = [dotnet, "vstest", target]
            elif action == "api":
                baseline = local(args.baseline)
                if baseline.suffix.lower() != ".nupkg" or not baseline.is_file() or target.suffix.lower() in {".sln", ".slnx"}:
                    parser.error("api requires a packable project and a local .nupkg baseline")
                # A unique SDK marker prevents a previous comparison from satisfying this one.
                marker = home / "validation.semaphore"
                cmd = [dotnet, "pack", target, "--no-build", "--no-restore", "-c", args.config,
                       "-o", home / "package", "-p:EnablePackageValidation=true",
                       "-p:DisablePackageBaselineValidation=false", f"-p:PackageValidationBaselinePath={baseline}",
                       f"-p:_ApiCompatValidatePackageSemaphoreFile={marker}", *flags]
            else:
                cmd = [dotnet, "build", target, "--no-restore", "-c", args.config, *flags]
                if args.sarif:
                    report = local(f"obj/agentapp-dotnet/{target.stem}.sarif", new=True)
                    # MSBuild splits unescaped commas into separate properties.
                    cmd += [f"-p:ErrorLog={report}%2Cversion=2.1"]
        if tests:
            results = local("obj/agentapp-dotnet/TestResults", new=True)
            cmd += ["/Logger:trx", f"/ResultsDirectory:{results}", "--", "RunConfiguration.TreatNoTestsAsError=true"]
        result = subprocess.run(cmd, env=env, stdin=subprocess.DEVNULL, check=False)
        if not result.returncode and action == "api" and not marker.is_file():
            raise ValueError("SDK package validation did not run. Check ApiCompat targets and IsPackable")
        return result.returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as exc:
        sys.exit(f"dotnet check: {exc}")
