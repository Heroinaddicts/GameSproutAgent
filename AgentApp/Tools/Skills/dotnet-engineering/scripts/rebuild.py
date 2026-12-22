"""Separate, approved operations for exporting and verifying ordinary C# libraries on Windows."""
import collections
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import xml.etree.ElementTree as ET
import zipfile


# Same release payload, including LICENSE, as Toolchains/deploy.py.
VERSION = "11.3.0.10298"
ILSPY_TREE = "cea77715be53cf2c835ab7e8c625be1d91d6803627aa2230b25c7be9b97baf65"
LIMIT = 256 * 1024 * 1024
ROOT = Path.cwd().resolve()


class Refused(Exception):
    """Fixed diagnostics only. Never include source, command lines or compiler messages."""


def direct(path, directory=False):
    info = path.lstat()
    valid = stat.S_ISDIR(info.st_mode) if directory else stat.S_ISREG(info.st_mode) and info.st_nlink == 1
    if not valid or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT or path.resolve(strict=True) != path:
        raise Refused("Use ordinary local files and directories without links")
    return info


def files(root, *, project=False):
    pending, total, count = [root], 0, 0
    while pending:
        folder = pending.pop()
        direct(folder, directory=True)
        for path in folder.iterdir():
            count += 1
            if count > 8192 or len(path.relative_to(root).parts) > 32:
                raise Refused("Directory entry or depth limit exceeded")
            if stat.S_ISDIR(path.lstat().st_mode):
                if project and (path.name.startswith(".") or path.name.lower() in ("bin", "obj", "node_modules")):
                    continue
                pending.append(path)
            else:
                total += direct(path).st_size
                if total > LIMIT:
                    raise Refused("Directory size limit exceeded")
                yield path


def probe(dotnet):
    skills = Path(__file__).resolve().parents[2]
    package = skills.parent / "EngineeringTools/ilspycmd"
    state = dict(version=VERSION, ready=False)
    try:
        if skills.name != "AgentSkills" or package.is_relative_to(ROOT):
            return dict(state, reason="Use the deployed skill outside the selected project")
        tree = hashlib.sha256()
        for path in sorted(files(package), key=lambda p: p.relative_to(package).as_posix()):
            with path.open("rb") as stream:
                tree.update(path.relative_to(package).as_posix().encode() + b"\0")
                tree.update(hashlib.file_digest(stream, "sha256").digest())
        if tree.hexdigest() != ILSPY_TREE:
            return dict(state, reason="Unexpected ILSpyCmd package digest")
        if not dotnet or not any((Path(dotnet).parent / "shared/Microsoft.NETCore.App").glob("10.*/coreclr.dll")):
            return dict(state, reason="ILSpyCmd requires the .NET 10 runtime")
    except (OSError, Refused):
        return dict(state, reason="Restore the verified EngineeringTools ILSpyCmd package")
    return dict(state, ready=True, path=str(package / "ilspycmd.dll"))


def copy_file(source, target):
    info = direct(source)
    if info.st_size > LIMIT:
        raise Refused("File size limit exceeded")
    target.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as src, target.open("xb") as dst:
        if not os.path.samestat(info, os.fstat(src.fileno())):
            raise Refused("Source changed during preparation")
        for block in iter(lambda: src.read(128 * 1024), b""):
            dst.write(block)
            if dst.tell() > info.st_size:
                raise Refused("Source grew during preparation")
    after = direct(source)
    if (not os.path.samestat(info, after) or after.st_mtime_ns != info.st_mtime_ns
            or target.stat().st_size != info.st_size):
        raise Refused("Source changed during preparation")


def execute(command, cwd, env, row):
    with tempfile.TemporaryFile(dir=cwd) as log:
        proc = subprocess.run(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=log,
                              stderr=subprocess.STDOUT, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
        if log.tell() > 16 * 1024 * 1024:
            raise Refused("Tool output limit exceeded")
        log.seek(0)
        codes = collections.Counter(re.findall(
            rb"\b(warning|error)\s+([A-Z][A-Z0-9]{0,12}\d{3,6})\s*:", log.read()))
    row["diagnostics"].extend(dict(severity=level.decode(), code=code.decode(), count=count)
                              for (level, code), count in codes.most_common(64))
    return proc.returncode == 0


def export(target, output, refs, found, home, env, report):
    report["stage"] = "toolchain"
    tool = probe(found["dotnet"])
    if not tool["ready"]:
        raise Refused(tool["reason"])
    report["stage"] = "input"
    snapshot = home / "input" / target.name
    copy_file(target, snapshot)
    # Stage next to the destination. Windows rename fails if the final name is taken.
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".export-") as stage:
        tree = Path(stage) / "project"
        tree.mkdir()
        args = [found["dotnet"], tool["path"], "--disable-updatecheck", "-p", "-o", tree]
        if refs:
            references = tree / "references"
            references.mkdir()
            direct(refs, directory=True)
            total = 0
            for path in refs.glob("*.dll"):
                if path.name.lower() == target.name.lower():
                    continue
                total += direct(path).st_size
                if total > LIMIT:
                    raise Refused("Reference folder exceeds the size limit")
                copy_file(path, references / path.name)
            args.extend(["-r", references])
        report["stage"] = "export"
        row = report["projects"][0]
        if not execute([*args, snapshot], home, env, row):
            raise Refused("ILSpyCmd could not export a complete project. Check the assembly and references")
        exported = list(files(tree))
        projects = [p for p in exported if p.suffix.lower() == ".csproj"]
        row["sourceFiles"] = sum(p.suffix.lower() == ".cs" for p in exported)
        if len(projects) != 1 or projects[0].parent != tree or not row["sourceFiles"]:
            raise Refused("Expected a C# project with exported sources")
        if refs:
            # Publish only DLLs actually referenced by the exported project.
            hints = {Path(e.text) for e in ET.parse(projects[0]).iter("HintPath") if e.text}
            for path in references.glob("*.dll"):
                if path.relative_to(tree) not in hints:
                    path.unlink()
        row["project"] = (output / projects[0].name).relative_to(ROOT).as_posix()
        tree.rename(output)
    report["stage"] = "exported"


# Build only the simple SDK project shape. No imported targets, custom tasks,
# property evaluation in values, analyzers or arbitrary command-line options.
PROPERTIES = {"AssemblyName", "RootNamespace", "OutputType", "TargetFramework", "LangVersion",
              "GenerateAssemblyInfo", "GenerateTargetFrameworkAttribute", "PlatformTarget",
              "AllowUnsafeBlocks", "CheckForOverflowUnderflow", "Nullable", "ImplicitUsings",
              "Deterministic", "Optimize", "DebugType", "Prefer32Bit"}
VALUE = re.compile(r"[\w +.-]*")


def project_snapshot(target, home, row):
    if home.is_relative_to(target.parent):
        raise Refused("Select a project separate from the temporary build directory")
    tree = home / "source"
    copy_file(target, tree / target.name)
    raw = (tree / target.name).read_text(encoding="utf-8-sig")
    if "<!" in raw:
        raise Refused("Project declarations requiring XML expansion or markup are not supported")
    project = ET.fromstring(raw)
    if project.tag != "Project" or project.attrib != {"Sdk": "Microsoft.NET.Sdk"}:
        raise Refused("Verify a single reviewed Microsoft.NET.Sdk C# project")
    for group in project:
        if group.attrib or group.tag not in ("PropertyGroup", "ItemGroup"):
            raise Refused("Project contains unsupported build instructions")
        for item in group:
            if group.tag == "PropertyGroup":
                if item.attrib or len(item) or item.tag not in PROPERTIES or not VALUE.fullmatch(item.text or ""):
                    raise Refused("Project requires unsupported properties")
                continue
            if not all(VALUE.fullmatch(v) for v in item.attrib.values()):
                raise Refused("Use literal dependency names and versions")
            if item.tag == "PackageReference" and set(item.attrib) == {"Include", "Version"} and not len(item):
                continue
            if item.tag != "Reference" or set(item.attrib) != {"Include"} or len(item) > 1:
                raise Refused("Only ordinary assembly and package references are supported")
            for hint in item:
                rel = Path(hint.text or "")
                if (hint.tag != "HintPath" or hint.attrib or len(hint) or rel.anchor or rel.suffix.lower() != ".dll"
                        or any(p.startswith(".") or not VALUE.fullmatch(p) for p in rel.parts)):
                    raise Refused("Reference paths must name local DLLs inside the exported directory")
                if (target.parent / rel).exists() and not (tree / rel).exists():
                    copy_file(target.parent / rel, tree / rel)
    for path in files(target.parent, project=True):
        if path.suffix.lower() == ".cs":
            copy_file(path, tree / path.relative_to(target.parent))
            row["sourceFiles"] += 1
    if not row["sourceFiles"]:
        raise Refused("Project contains no C# sources")
    return tree / target.name


def local_feed(folder, home):
    if not folder:
        return None
    destination = home / "feed"
    destination.mkdir()
    direct(folder, directory=True)
    size = expanded = 0
    for package in folder.glob("*.nupkg"):
        size += direct(package).st_size
        if size > LIMIT:
            raise Refused("Local package directory exceeds the size limit")
        path = destination / package.name
        copy_file(package, path)
        with zipfile.ZipFile(path) as archive:
            for entry in archive.infolist():
                expanded += entry.file_size
                name = entry.filename.replace("\\", "/").lower()
                if expanded > LIMIT or ":" in name or name.startswith("/") or ".." in name.split("/"):
                    raise Refused("Check the local package sizes and file names")
                if name.endswith((".props", ".targets")) or "analyzers" in name.split("/") or name.startswith("tools/"):
                    raise Refused("Use offline dependencies without build extensions or analyzers")
    return destination


def verify(target, output, feed, settings, home, env, flags, restore, check_artifact, report):
    row = report["projects"][0]
    row["project"] = target.relative_to(ROOT).as_posix()
    project = project_snapshot(target, home, row)
    packages = local_feed(feed, home)
    config = settings["config"]
    args = [*flags, "-p:ImportDirectoryBuildProps=false", "-p:ImportDirectoryBuildTargets=false",
            "-p:ImportDirectoryPackagesProps=false", "-p:RunAnalyzers=false", "-p:EnableNETAnalyzers=false",
            "-p:DisableImplicitNuGetFallbackFolder=true", "-clp:NoSummary", "-v:minimal"]
    report["stage"] = "restore"
    row["restore"] = "failed"
    if not execute(restore(settings, project, home, packages, args), home, env, row):
        raise Refused("Offline restore failed. Check targeting packs and the approved local package feed")
    row["restore"] = "passed"
    report["stage"] = "compile"
    row["build"] = "failed"
    binaries = home / "compiled"
    # Build only (no implicit restore). MSBuild reports references even when
    # compilation fails, so a type error need not be guessed from message text.
    outcome = home / "msbuild.json"
    cmd = [settings["dotnet"], "msbuild", project, "-t:Build", "-p:Configuration=" + config,
           f"-p:OutputPath={binaries}", "-getItem:ReferencePath", "-getProperty:TargetPath,AssemblyName",
           f"-getResultOutputFile:{outcome}", *args]
    passed = execute(cmd, home, env, row)
    row["build"] = "passed" if passed else "failed"
    result = json.loads(outcome.read_bytes()) if outcome.is_file() else {}
    required = {ref.attrib["Include"].casefold() for ref in ET.parse(project).iter("Reference")}
    resolved = result.get("Items", {}).get("ReferencePath", [])
    available = {Path(ref["Identity"]).stem.casefold() for ref in resolved}
    if "ReferencePath" in result.get("Items", {}) and required - available:
        row["unresolvedReferences"] = len(required - available)
        report["stage"] = "dependencies"
        raise Refused("Unresolved assembly references. Check the approved dependency directory")
    if not passed:
        raise Refused("Compilation failed. Review the compiler diagnostics before editing the exported source")
    report["stage"] = "artifact"
    properties = result.get("Properties", {})
    artifact = Path(properties.get("TargetPath", ""))
    if artifact.parent != binaries or artifact.suffix.lower() not in (".dll", ".exe"):
        raise Refused("MSBuild did not identify a new assembly in the isolated output directory")
    size = direct(artifact).st_size
    try:
        assembly, fingerprint = check_artifact(artifact)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError):
        raise Refused("Unable to verify the new managed assembly with the private REA runtime") from None
    if not assembly or assembly != properties.get("AssemblyName"):
        raise Refused("The new assembly identity does not match the build")
    if output:
        with tempfile.TemporaryDirectory(dir=output.parent, prefix=".verified-") as stage:
            bundle = Path(stage) / "result"
            copy_file(artifact, bundle / artifact.name)
            with (bundle / artifact.name).open("rb") as stored:
                if hashlib.file_digest(stored, "sha256").hexdigest() != fingerprint:
                    raise Refused("The saved artifact does not match the verified build")
            bundle.rename(output)
    row["artifact"] = dict(verified=True, assembly=assembly, bytes=size, sha256=fingerprint, retained=bool(output))
    report["stage"] = "verified"


def run(args, found, data_path, sdk_environment, restore, check_artifact):
    row = dict(project=None, sourceFiles=0, restore="not_run", build="not_run",
               artifact=dict(verified=False), diagnostics=[])
    report = dict(ok=False, stage="input", projects=[row])
    exporting = args.action == "reconstruct"
    try:
        if (not args.project or args.method or args.evidence or args.sarif or args.baseline
                or (exporting and (not args.output or args.feed)) or (not exporting and args.references)):
            raise Refused("Check the input and options for this action")
        target = data_path(args.project, {".dll", ".exe"} if exporting else {".csproj"})
        output = data_path(args.output, None, new=True) if args.output else None
        refs = data_path(args.references, None) if args.references else None
        feed = data_path(args.feed, None) if args.feed else None
        if not found["dotnet"] or (not exporting and not found["sdks"]):
            report["stage"] = "toolchain"
            raise Refused("Install the required .NET runtime or SDK and check probe")
        with tempfile.TemporaryDirectory(prefix="verification-") as temp:
            home = Path(temp)
            env, flags = sdk_environment(home, home / "packages")
            env["DOTNET_CLI_UI_LANGUAGE"] = "en-US"
            if exporting:
                export(target, output, refs, found, home, env, report)
            else:
                verify(target, output, feed, dict(found, config=args.config), home, env, flags, restore, check_artifact, report)
        report["ok"] = True
    except Refused as exc:
        report["diagnostic"] = str(exc)
    except (OSError, ValueError, ET.ParseError, zipfile.BadZipFile, subprocess.SubprocessError):
        report["diagnostic"] = "Check the selected project, dependencies and a new writable output directory"
    print(json.dumps(report))
    return 0 if report["ok"] else 1
