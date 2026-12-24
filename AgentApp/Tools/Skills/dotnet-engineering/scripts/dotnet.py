"""Windows .NET project checks. Run with an approved Python 3.11+ in isolated mode."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import stat
import runpy
from functools import partial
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


def selection(*names):
    helper = Path(__file__).absolute().with_name("host_tools.py")
    return runpy.run_path(str(helper))["selected"](*names)


def build_tools():
    return selection("msbuild", "dotnet", "ildasm", "sdk", "roslyn", "nuget", "vstest")


def installed(*paths):
    return next((str(p) for p in paths if p.is_file() and p.resolve(strict=True) == p), None)


def inventory(chosen):
    dotnet, sdk = chosen["dotnet"].parent, chosen["sdk"].parent
    vs = chosen["msbuild"].parents[4]
    sdks = {sdk.name: {
        "msbuild": str(chosen["sdk"]), "roslyn": str(chosen["roslyn"]),
        "nuget": str(chosen["nuget"]), "vstest": str(chosen["vstest"]),
        "apiCompat": installed(*sdk.glob("Sdks/Microsoft.NET.Sdk/tools/net*.*/Microsoft.DotNet.ApiCompat.Task.dll")),
    }}
    refs = X86 / "Reference Assemblies/Microsoft/Framework/.NETFramework"
    return {
        "host": HOST, "dotnet": str(chosen["dotnet"]), "sdks": sdks,
        "netstandard20Feed": reference_feed(),
        "ildasm": str(chosen["ildasm"]),
        "referencePacks": sorted(str(p) for p in (dotnet / "packs").glob("*.Ref/*/ref/*") if any(p.glob("*.dll"))),
        "frameworkPacks": sorted(str(p.parent) for p in refs.glob("v*/mscorlib.dll") if p.is_file()),
        "msbuild": str(chosen["msbuild"]),
        "frameworkRoslyn": installed(vs / "MSBuild/Current/Bin/Roslyn/csc.exe"),
        "frameworkVstest": installed(*(vs / "Common7/IDE/Extensions/TestPlatform" / name
                                       for name in (f"vstest.console.{HOST}.exe", "vstest.console.exe"))),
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


ASSEMBLY_LIMIT = 32 * 1024 * 1024
DOCUMENT_LIMIT = 4 * 1024 * 1024


class PreparationError(ValueError):
    """Only fixed messages may leave the preparation process."""


def standalone(path, info=None):
    if info is None:
        info = path.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
            or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise PreparationError("Expected an ordinary file without links")
    return info


def rea_runtime():
    launcher = Path(__file__).resolve().parents[3]
    try:
        backend = rebuild_skill("backend")
        relative = backend.PINS["RuntimePath"]
        root = next((p / relative for p in (launcher, *launcher.parents)
                     if not (p / relative).is_relative_to(ROOT) and (p / relative).is_dir()), None)
        if root is None or ROOT.is_relative_to(root) or root.resolve(strict=True) != root:
            raise PreparationError("Use a separate local REA package outside the project")
        return backend.verify_runtime(root, {"amd64": "x64", "arm64": "arm64"}[HOST])
    except (OSError, ValueError, KeyError):
        raise PreparationError("Restore the verified Node and REA runtime outside the project") from None


def data_path(value, suffixes, *, new=False):
    path = Path(value)
    if ((suffixes is not None and path.suffix.lower() not in suffixes)
            or path.anchor or ":" in value or ROOT.drive.startswith("\\")
            or any(part.startswith(".") or part.endswith((" ", ".")) or
                   re.match(r"(?i)^(?:credentials|secrets?|tokens?|passwords?|auth|keystore|wallet|node_modules|"
                            r"__pycache__|con|prn|aux|nul|com\d|lpt\d)(?:\.|$)", part) for part in path.parts)):
        raise PreparationError("Use a non-sensitive project-relative file")
    candidate = local(value, new=new)
    if new and (os.path.lexists(candidate) or not candidate.parent.is_dir()):
        raise PreparationError("Select a new destination in an existing project directory")
    return candidate


def read_input(path, limit):
    before = standalone(path)
    if not 0 < before.st_size <= limit:
        raise PreparationError("Empty input or size limit exceeded")
    with path.open("rb") as stream:
        if not os.path.samestat(before, os.fstat(stream.fileno())):
            raise PreparationError("Input changed during inspection")
        data = stream.read(limit + 1)
    after = standalone(path)
    if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns or len(data) != before.st_size:
        raise PreparationError("Input changed during inspection")
    return data


def observations(inputs):
    def unique(pairs):
        result = dict(pairs)
        if len(pairs) != len(result):
            raise PreparationError("Duplicate JSON keys")
        return result

    payload = bytearray(b'{"native_observations":[')
    for index, filename in enumerate(inputs):
        raw = read_input(data_path(filename, {".json"}), DOCUMENT_LIMIT - len(payload))
        record = json.loads(raw.decode("utf-8"), object_pairs_hook=unique)
        if (not isinstance(record, dict) or record.get("operation") not in ("inspect_macho", "analyze_function")
                or "kind" in record or record.get("evidence_format") != 2
                or not isinstance(record.get("normalized_result"), dict) or not record.get("evidence_id")):
            raise PreparationError("Supply one complete supported native REA Evidence object per file")
        if index:
            payload.extend(b",")
        payload.extend(raw)  # Preserve the producer's record, including number spellings.
    return bytes(payload) + b"]}"


def capture(command, home, env, *, timeout=30):
    # No provider diagnostics, IL listing, or full Evidence goes to the terminal.
    with tempfile.TemporaryFile(dir=home) as output:
        result = subprocess.run(command, cwd=home, env=env, stdin=subprocess.DEVNULL, stdout=output,
                                stderr=subprocess.DEVNULL, timeout=timeout, creationflags=subprocess.CREATE_NO_WINDOW)
        if result.returncode or not 0 < output.tell() <= 2 * ASSEMBLY_LIMIT:
            raise PreparationError("Tool rejected the input or exceeded the output limit")
        output.seek(0)
        return output.read()


def capture_rea(command, home, env):
    # Hold capacity only for the REA child. Compilation, ILDasm and user
    # input preparation run outside the service's execution budget.
    with rebuild_skill("backend").rea_lease(30) as remaining:
        return capture(command, home, env, timeout=remaining())


def reconstruction(tool, members, tokens, snapshot, home, env):
    options = ["/utf8", "/tokens", "/noca"]
    listing = capture([tool, *options, snapshot], home, env).decode("utf-8-sig")
    # Extract whole ILDasm declarations by their printed MethodDef tokens.
    # Only REA interprets metadata and computes the per-build method locks.
    marker = re.compile(r"(?m)^([ \t]*)(?:\.method[ \t]+/\*(06[0-9a-fA-F]{6})\*/|\}[ \t]+// end of method[^\r\n]*)")
    lines = {}
    start = None
    for match in marker.finditer(listing):
        if match[2]:
            if start is not None:
                raise PreparationError("Incomplete ILDasm method listing")
            start = match
        elif start is not None and start[1] == match[1]:
            token = "0x" + start[2].lower()
            if token in tokens:
                if token in lines:
                    raise PreparationError("Ambiguous ILDasm method token")
                lines[token] = listing[start.start():match.end()]
            start = None
    methods = []
    for token in tokens:
        matches = [m for m in members["methods"] if m["token"] == token]
        if (len(matches) != 1 or token not in lines or matches[0]["body"]["status"] != "present"
                or not matches[0]["body"]["normalized_il_sha256"]):
            raise PreparationError("Select a MethodDef with a complete observed body from this build")
        method = matches[0]
        methods.append(dict(token=method["token"], signature_sha256=method["signature"]["raw_sha256"],
                            normalized_il_sha256=method["body"]["normalized_il_sha256"],
                            reconstruction=dict(kind="decompiled-il", language="il", text=lines[token])))
    with Path(tool).open("rb") as stream:
        identity = hashlib.file_digest(stream, "sha256").hexdigest()
    producer = dict(name="Microsoft ILDasm", family="other", options=options, executable_sha256=identity)
    return json.dumps(dict(decompiler=producer, methods=methods), ensure_ascii=False).encode()


def rea_command(home):
    node, package = rea_runtime()
    return [node, "--permission", f"--allow-fs-read={package}", f"--allow-fs-read={home}",
            "--no-addons", "--no-global-search-paths", "--disallow-code-generation-from-strings",
            "--max-old-space-size=192", package / "scripts/rea.mjs"]


def check_artifact(path):
    # Only inspect fresh output. Do not reflect over or execute either assembly.
    with tempfile.TemporaryDirectory(prefix="artifact-") as temp:
        home = Path(temp)
        snapshot = home / "build.dll"
        snapshot.write_bytes(read_input(path, ASSEMBLY_LIMIT))
        command = [*rea_command(home), "inspect-managed-artifact", snapshot, "--json",
                   "--no-retain", "--detail", "complete", "--max-snapshot-bytes", str(ASSEMBLY_LIMIT),
                   "--max-metadata-representation-bytes", "16777216"]
        evidence = json.loads(capture_rea(command, home, inspection_environment(temp)))
    facts = evidence["normalized_result"]
    artifact = facts["artifact"]
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if (evidence["operation"] != "inspect_managed_artifact" or facts["metadata"]["status"] != "complete"
            or evidence["subject"]["identity"]["sha256"] != digest or artifact["sha256"] != digest
            or artifact["byte_length"] != path.stat().st_size or not facts.get("assembly")):
        raise PreparationError("Cannot establish the managed assembly identity")
    return facts


def inspection_environment(temp):
    return dict(SystemRoot=str(WINDOWS), WINDIR=str(WINDOWS), TEMP=temp, TMP=temp, USERPROFILE=temp,
                HOME=temp, APPDATA=temp, LOCALAPPDATA=temp)


def prepare(args):
    importing = args.action == "prepare-import"
    if (not args.project or not args.output or args.feed or args.baseline or args.sarif
            or bool(args.method) != importing or bool(args.evidence) == importing):
        raise PreparationError("Use a managed assembly, --output and only the corresponding --method or --evidence")
    target = data_path(args.project, {".dll", ".exe"})
    output = data_path(args.output, {".json"}, new=True)
    if importing:
        if len(set(args.method)) != len(args.method) or not all(re.fullmatch("0x06[0-9a-f]{6}", t) for t in args.method):
            raise PreparationError("Specify distinct MethodDef tokens from this build")
    else:
        payload = observations(args.evidence)
    # Both operations use the independently verified REA package. Only
    # importing invokes ILDasm. Neither operation starts the .NET SDK.
    chosen = selection("ildasm") if importing else selection()
    assembly = read_input(target, ASSEMBLY_LIMIT)
    digest = hashlib.sha256(assembly).hexdigest()
    with tempfile.TemporaryDirectory(prefix="managed-check-") as temp:
        home = Path(temp)
        env = inspection_environment(temp)
        snapshot = home / "input.dll"
        snapshot.write_bytes(assembly)
        cli = rea_command(home)

        def invoke(action, document, *flags):
            response = json.loads(capture_rea([*cli, action, document, "--json", "--no-retain", *flags], home, env))
            if response["operation"] != action.replace("-", "_"):
                raise PreparationError("Unexpected REA operation")
            return response

        inspect = "inspect-managed-members" if importing else "inspect-managed-native-boundaries"
        flags = ["--detail", "complete"] if importing else []
        source = invoke(inspect, snapshot, "--max-snapshot-bytes", str(ASSEMBLY_LIMIT),
                        "--max-metadata-representation-bytes", "16777216", *flags)
        if (source["subject"]["identity"]["sha256"] != digest
                or source["normalized_result"]["artifact"]["sha256"] != digest):
            raise PreparationError("Unexpected REA input identity")
        if importing:
            payload = reconstruction(chosen["ildasm"], source["normalized_result"], args.method, snapshot, home, env)
        if len(payload) > DOCUMENT_LIMIT:
            raise PreparationError("Select fewer items to fit the 4 MiB document limit")
        # Only the private CLI validation request contains the managed source.
        key = b"static_members" if importing else b"managed_boundaries"
        request = home / "request.json"
        request.write_bytes(b'{"' + key + b'":' + json.dumps(source).encode() + b"," + payload[1:])
        action = "import-managed-reconstruction" if importing else "verify-managed-native-boundaries"
        result = invoke(action, request)["normalized_result"]
        # A verification is multi-source. Its subject is not a single PE file.
        origin = result["static_observation" if importing else "managed_boundary"]
        if origin["artifact_sha256"] != digest or origin["evidence_id"] != source["evidence_id"]:
            raise PreparationError("Unexpected REA result identity")
        if importing:
            count = result["summary"]["decompiled_il_methods"]
            if result["executed"] is not False or count != len(args.method):
                raise PreparationError("Incomplete REA import")
        else:
            count = result["native_observations"]["accepted"]
            if count != len(args.evidence):
                raise PreparationError("Incomplete REA native observations")
        if read_input(target, ASSEMBLY_LIMIT) != assembly:
            raise PreparationError("Assembly changed during validation")
        # Publish without replacing an existing file, including on racing writers.
        with tempfile.TemporaryDirectory(dir=output.parent, prefix=".managed-") as pending:
            candidate = Path(pending) / "document.json"
            candidate.write_bytes(payload)
            candidate.rename(data_path(args.output, {".json"}, new=True))  # Windows rename is no-replace.
    print(json.dumps(dict(ok=True, operation=action.replace("-", "_"), accepted=count)))


def sdk_environment(chosen, home, packages):
    temp = str(home)
    dotnet = chosen["dotnet"].parent
    # Resolve the CLI SDK from a neutral working directory. Never resolve a
    # project-supplied SDK search path or consult the interactive CLI profile.
    if any(os.path.lexists(p / "global.json") for p in (home, *home.parents)):
        raise ValueError("Choose an isolated scratch directory without global.json")
    env = dict(SystemRoot=str(WINDOWS), WINDIR=str(WINDOWS), ProgramFiles=str(PF), ProgramW6432=str(PF),
               PATH=f"{dotnet};{WINDOWS / 'System32'}", DOTNET_ROOT=str(dotnet),
               DOTNET_MULTILEVEL_LOOKUP="0",
               TEMP=temp, TMP=temp, USERPROFILE=temp, HOME=temp, APPDATA=temp, LOCALAPPDATA=temp,
               DOTNET_CLI_HOME=temp, DOTNET_NOLOGO="1", DOTNET_CLI_TELEMETRY_OPTOUT="1",
               DOTNET_GENERATE_ASPNET_CERTIFICATE="false", DOTNET_CLI_WORKLOAD_UPDATE_NOTIFY_DISABLE="1",
               NUGET_PACKAGES=str(packages), NUGET_CERT_REVOCATION_MODE="offline", NUGET_XMLDOC_MODE="skip",
               MSBUILDDISABLENODEREUSE="1", MSBUILDUSESERVER="0", VSCMD_SKIP_SENDTELEMETRY="1")
    if "sdk" in chosen:
        sdks = str(chosen["sdk"].parent / "Sdks")
        env.update(MSBuildSDKsPath=sdks, DOTNET_MSBUILD_SDK_RESOLVER_CLI_DIR=str(dotnet),
                   DOTNET_MSBUILD_SDK_RESOLVER_SDKS_DIR=sdks)
    env["ProgramFiles(x86)"] = str(X86)
    return env, ["-p:UseSharedCompilation=false", "-p:NuGetAudit=false", "-nr:false", "-noAutoResponse"]


def offline_restore(found, target, home, feed, flags):
    packages = found["netstandard20Feed"]
    feeds = []
    if packages["ready"]:
        feeds.append(Path(packages["path"]))
    elif packages["reason"] != "not installed":
        raise ValueError("Invalid EngineeringTools/nuget: " + packages["reason"])
    if feed is not None:
        if not feed.is_dir():
            raise ValueError("--feed must be a local directory")
        feeds.append(feed)
    if not feeds:
        feeds.append(home / "empty-feed")
        feeds[0].mkdir(exist_ok=True)
    config = home / "isolated.config"
    config.write_text("<configuration><packageSources><clear/></packageSources></configuration>", encoding="utf-8")
    cmd = [found["dotnet"], "restore", target, "--configfile", config,
           "-p:RestoreAdditionalProjectSources=", "-p:RestoreFallbackFolders=",
           "-p:RestoreAdditionalProjectFallbackFolders=", *flags]
    for directory in feeds:
        cmd.extend(["--source", directory])
    return cmd


def rebuild_skill(name="rebuild"):
    # -I excludes the project and script directories from the module search path.
    path = Path(__file__).resolve().with_name(name + ".py")
    standalone(path)
    spec = importlib.util.spec_from_file_location(name, path)
    skill = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(skill)
    sys.modules[name] = skill
    return skill


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("action", choices=("probe", "restore", "build", "dependencies", "api", "msbuild",
                                           "vstest", "framework-test", "prepare-import", "prepare-observations",
                                           "reconstruct", "verify-build", "reconstruct-set", "verify-set", "api-compare"))
    parser.add_argument("project", nargs="?")
    parser.add_argument("--config", choices=("Debug", "Release"), default="Release")
    parser.add_argument("--feed", help="Local folder of approved .nupkg files")
    parser.add_argument("--baseline", help="Existing reference package for api")
    parser.add_argument("--sarif", action="store_true", help="Roslyn diagnostics for one C# project")
    parser.add_argument("--method", action="append", type=str.lower, help="One MethodDef token per selected method")
    parser.add_argument("--evidence", action="append", help="One complete native REA Evidence JSON file")
    parser.add_argument("--output", help="New JSON file for material, or a new directory for C# export or build")
    parser.add_argument("--references", help="Project directory of approved assembly references")
    args = parser.parse_args()
    action = args.action
    if action in ("api-compare", "reconstruct", "verify-build", "reconstruct-set", "verify-set"):
        # ILSpyCmd and ApiCompat run as packaged DLLs. Verify the host and
        # shared runtime here and the tool's complete tree in rebuild.probe.
        # Compilation also uses the SDK, Roslyn and every targeting pack.
        if action in ("verify-build", "verify-set"):
            chosen = build_tools()
            found = inventory(chosen)
        else:
            chosen = selection("dotnet")
            found = {"dotnet": str(chosen["dotnet"])}
        environment = partial(sdk_environment, chosen)
        rebuild = rebuild_skill()
        if action == "api-compare":
            return rebuild.compare_api(args, found, data_path, environment, check_artifact)
        group = rebuild_skill("multi") if action.endswith("-set") else None
        return rebuild.run(args, found, data_path, environment, offline_restore, check_artifact, group)
    if args.references is not None:
        parser.error("--references applies only to reconstruct")
    if action in ("prepare-import", "prepare-observations"):
        try:
            prepare(args)
            return 0
        except PreparationError as exc:
            message = str(exc)
        except (OSError, ValueError, subprocess.SubprocessError, KeyError, TypeError, RecursionError):
            message = "Check local project files, SDK installation and REA package. No document published"
        print(json.dumps(dict(ok=False, diagnostic=message)))
        return 1
    if args.method or args.evidence or args.output:
        parser.error("--method, --evidence and --output apply only to document preparation")
    if action == "probe":
        found = inventory(build_tools())
        rebuild = rebuild_skill()
        found["ilspycmd"] = rebuild.probe(found["dotnet"])
        found["apiCompat"] = rebuild.probe(found["dotnet"], api=True)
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
    chosen = build_tools()
    found = inventory(chosen)
    for folder in (target.parent, *target.parents[1:]):
        config = folder / "global.json"
        if os.path.lexists(config):
            if not config.is_relative_to(ROOT) or config.resolve(strict=True) != config or config.stat().st_size > 65536:
                raise ValueError("SDK selection is outside the approved project")
            declared = json.loads(config.read_text(encoding="utf-8-sig"))
            sdk_policy = declared.get("sdk", {}) if isinstance(declared, dict) else None
            if (not isinstance(sdk_policy, dict) or set(sdk_policy) - {"version", "rollForward", "allowPrerelease"}
                    or sdk_policy.get("version", next(iter(found["sdks"]))) not in found["sdks"]):
                raise ValueError("This project's SDK selection does not match Setup.ps1")
    with tempfile.TemporaryDirectory(prefix="dotnet-check-") as temp:
        home = Path(temp)
        work = local("obj/agentapp-dotnet", new=True)
        work.mkdir(parents=True, exist_ok=True)
        env, flags = sdk_environment(chosen, home, local("obj/agentapp-dotnet/packages", new=True))
        if action == "msbuild":
            cmd = [need(found["msbuild"], "Visual Studio MSBuild"), target, "-t:Build",
                   "-p:Configuration=" + args.config, *flags]
        elif action == "framework-test":
            cmd = [need(found["frameworkVstest"], "Visual Studio Test Platform"), target]
        else:
            dotnet = need(found["dotnet"], "verified .NET SDK")
            need(found["sdks"], ".NET SDK")
            if action == "restore":
                cmd = offline_restore(found, target, home, local(args.feed) if args.feed else None, flags)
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
        result = subprocess.run(cmd, cwd=home, env=env, stdin=subprocess.DEVNULL, check=False)
        if not result.returncode and action == "api" and not marker.is_file():
            raise ValueError("SDK package validation did not run. Check ApiCompat targets and IsPackable")
        return result.returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as exc:
        sys.exit(f"dotnet check: {exc}")
