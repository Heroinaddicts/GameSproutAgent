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
APICOMPAT_TREE = "8236a60020b34bc9e1e14a6f5b5fac747262c395b66d1c93c0261e234480fe6b"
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


def probe(dotnet, *, api=False):
    skills = Path(__file__).resolve().parents[2]
    folder, tool, expected = (("apicompat", "Microsoft.DotNet.ApiCompat.Tool.dll", APICOMPAT_TREE)
                              if api else ("ilspycmd", "ilspycmd.dll", ILSPY_TREE))
    package = skills.parent / "EngineeringTools" / folder
    state = dict(version="11.0.101" if api else VERSION, ready=False)
    try:
        if skills.name != "AgentSkills" or package.is_relative_to(ROOT):
            return dict(state, reason="Use the deployed skill outside the selected project")
        tree = hashlib.sha256()
        for path in sorted(files(package), key=lambda p: p.relative_to(package).as_posix()):
            with path.open("rb") as stream:
                tree.update(path.relative_to(package).as_posix().encode() + b"\0")
                tree.update(hashlib.file_digest(stream, "sha256").digest())
        if tree.hexdigest() != expected:
            return dict(state, reason="Unexpected package digest for " + folder)
        if not dotnet or not any((Path(dotnet).parent / "shared/Microsoft.NETCore.App").glob("10.*/coreclr.dll")):
            return dict(state, reason=folder + " requires the .NET 10 runtime")
    except (OSError, Refused):
        return dict(state, reason="Restore the verified EngineeringTools package for " + folder)
    return dict(state, ready=True, path=str(package / tool))


def compare_api(args, found, data_path, environment, inspect):
    report = dict(ok=False, stage="input", strict=True, compatible=None, diagnostics=[])
    try:
        if (not args.project or not args.baseline or args.output or args.method or args.feed
                or args.evidence or args.sarif or args.references):
            raise Refused("Select two authorized managed DLLs with --baseline")
        inputs = [data_path(path, {".dll"}) for path in (args.baseline, args.project)]
        report["stage"] = "toolchain"
        tool = probe(found["dotnet"], api=True)
        if not tool["ready"]:
            raise Refused(tool["reason"])
        report["stage"] = "input"
        with tempfile.TemporaryDirectory(prefix="api-check-") as temp:
            home = Path(temp)
            env, _ = environment(home, home / "packages")
            cmd = [found["dotnet"], tool["path"], "--strict-mode", "--enable-rule-attributes-must-match",
                   "--enable-rule-cannot-change-parameter-name"]
            for side, path in zip(("left", "right"), inputs):
                snapshot = home / side / "library.dll"
                copy_file(path, snapshot)
                facts = inspect(snapshot)
                report[side + "Sha256"] = facts["artifact"]["sha256"]
                cmd.extend(["--" + side, snapshot])
            report["stage"] = "compare"
            with tempfile.TemporaryFile(dir=home) as log:
                proc = subprocess.run(cmd, env=env, cwd=home, stdin=subprocess.DEVNULL, stdout=log,
                                      stderr=subprocess.STDOUT, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
                if log.tell() > 16 * 1024 * 1024:
                    raise Refused("API comparison exceeded the diagnostic limit")
                log.seek(0)
                codes = collections.Counter(re.findall(rb"(?m)^\s*(CP\d{4,6}):", log.read()))
            report["diagnostics"] = [dict(code=key.decode(), count=n) for key, n in codes.most_common(64)]
            if proc.returncode == 0 and not codes:
                report.update(ok=True, stage="compared", compatible=True)
            elif proc.returncode == 1 and codes:
                report.update(stage="compared", compatible=False)
            else:
                raise Refused("ApiCompat could not establish compatibility")
    except Refused as exc:
        report["diagnostic"] = str(exc)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError):
        report["diagnostic"] = "Check both DLLs and the verified REA and ApiCompat packages"
    print(json.dumps(report))
    return 0 if report["ok"] else 1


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
        project = exported_project(tree, row)
        if refs:
            # Publish only DLLs actually referenced by the exported project.
            hints = {Path(e.text) for e in ET.parse(project).iter("HintPath") if e.text}
            for path in references.glob("*.dll"):
                if path.relative_to(tree) not in hints:
                    path.unlink()
        row["project"] = (output / project.name).relative_to(ROOT).as_posix()
        tree.rename(output)
    report["stage"] = "exported"


def exported_project(tree, row):
    exported = list(files(tree))
    projects = [p for p in exported if p.suffix.lower() == ".csproj"]
    row["sourceFiles"] = sum(p.suffix.lower() == ".cs" for p in exported)
    if len(projects) != 1 or projects[0].parent != tree or not row["sourceFiles"]:
        raise Refused("Expected a C# project with exported sources")
    return projects[0]


# Build only the simple SDK project shape. No imported targets, custom tasks,
# property evaluation in values, analyzers or arbitrary command-line options.
PROPERTIES = {"AssemblyName", "RootNamespace", "OutputType", "TargetFramework", "LangVersion",
              "GenerateAssemblyInfo", "GenerateTargetFrameworkAttribute", "PlatformTarget",
              "AllowUnsafeBlocks", "CheckForOverflowUnderflow", "Nullable", "ImplicitUsings",
              "Deterministic", "Optimize", "DebugType", "Prefer32Bit", "EnableDefaultEmbeddedResourceItems"}
VALUE = re.compile(r"[\w +.-]*")


def read_xml(path):
    if direct(path).st_size > 16 * 1024 * 1024:
        raise Refused("Project or resource document exceeds the size limit")
    raw = path.read_text(encoding="utf-8-sig")
    if re.search(r"<!\s*(?:DOCTYPE|ENTITY)", raw, re.IGNORECASE):
        raise Refused("Project declarations requiring XML expansion or markup are not supported")
    return ET.fromstring(raw)


def relative(value):
    path = Path(value)
    if (not path.parts or path.anchor or any(p.startswith(".") or p.endswith((" ", "."))
                                             or not VALUE.fullmatch(p) for p in path.parts)):
        raise Refused("Only local literal paths within the project are supported")
    return path


def framework(facts):
    tfms = facts["target_frameworks"]
    match = len(tfms) == 1 and re.fullmatch(r"\.NET(Standard|CoreApp|Framework),Version=v(\d+)\.(\d+)(\.\d+)?", tfms[0])
    if not match:
        raise Refused("Expected one explicit supported target framework")
    kind, major, minor, patch = match.groups()
    if kind == "Framework":
        return "net" + major + minor + (patch or "").replace(".", "")
    prefix = "netstandard" if kind == "Standard" else "netcoreapp" if int(major) < 5 else "net"
    return prefix + major + "." + minor


def declared_frameworks(text):
    names = [v.strip() for v in (text or "").split(";")]
    if (not 1 <= len(names) <= 16 or len(set(names)) != len(names) or
            not all(re.fullmatch(r"net(?:standard|coreapp)?\d{1,3}(?:\.\d{1,2})?", t) for t in names)):
        raise Refused("Specify distinct literal target frameworks in the project")
    return names


def check_strings(path):
    # MSBuild can resolve CLR types or external ResXFileRef targets. Admit
    # only direct string data. Re-serialize to remove encoding ambiguity.
    xml = read_xml(path)
    if xml.tag != "root" or xml.attrib:
        raise Refused("Expected a string-only resource file")
    for entry in xml:
        if entry.tag in ("{http://www.w3.org/2001/XMLSchema}schema", "resheader"):
            continue
        if (entry.tag != "data" or set(entry.attrib) - {"name", "{http://www.w3.org/XML/1998/namespace}space"}
                or not entry.get("name") or len(entry.findall("value")) != 1
                or any(c.tag not in ("comment", "value") or c.attrib or len(c) for c in entry)):
            raise Refused("Resource includes non-string values or external references")
    for entry in list(xml):
        if entry.tag != "data":
            xml.remove(entry)
    ET.ElementTree(xml).write(path, encoding="utf-8")


def project_snapshot(target, tree, row, peers=None):
    if tree.is_relative_to(target.parent):
        raise Refused("Select a project separate from the temporary build directory")
    copy_file(target, tree / target.name)
    project = read_xml(tree / target.name)
    if project.tag != "Project" or project.attrib != {"Sdk": "Microsoft.NET.Sdk"}:
        raise Refused("Verify a single reviewed Microsoft.NET.Sdk C# project")
    resources = set()
    props = set()
    for group in project:
        if group.attrib or group.tag not in ("PropertyGroup", "ItemGroup"):
            raise Refused("Project contains unsupported build instructions")
        for item in group:
            if group.tag == "PropertyGroup":
                if item.tag == "TargetFrameworks":
                    if item.attrib or len(item) or peers is not None or item.tag in props:
                        raise Refused("Only simple standalone multi-target projects are supported")
                    declared_frameworks(item.text)
                    props.add(item.tag)
                    continue
                if (item.attrib or len(item) or item.tag not in PROPERTIES or item.tag in props
                        or not VALUE.fullmatch(item.text or "")):
                    raise Refused("Project requires unsupported properties")
                props.add(item.tag)
                continue
            if item.tag == "ProjectReference" and peers is not None:
                if len(item) or set(item.attrib) != {"Include"} or Path(item.get("Include")) not in peers:
                    raise Refused("Project reference is outside the reviewed assembly set")
                continue
            if item.tag == "None" and not len(item) and set(item.attrib) == {"Remove"}:
                relative(item.get("Remove"))
                continue
            if item.tag == "EmbeddedResource":
                rel = relative(item.get("Include", ""))
                if (len(item) or set(item.attrib) - {"Include", "LogicalName", "WithCulture"}
                        or item.get("WithCulture", "false") != "false" or not VALUE.fullmatch(item.get("LogicalName", ""))
                        or rel in resources or rel.suffix.lower() in (".cs", ".props", ".targets", ".dll", ".csproj")):
                    raise Refused("Unsupported embedded resource declaration")
                resources.add(rel)
                continue
            if not all(VALUE.fullmatch(v) for v in item.attrib.values()):
                raise Refused("Use literal dependency names and versions")
            if item.tag == "PackageReference" and set(item.attrib) == {"Include", "Version"} and not len(item):
                continue
            if item.tag != "Reference" or set(item.attrib) != {"Include"} or len(item) > 1:
                raise Refused("Only ordinary assembly and package references are supported")
            for hint in item:
                rel = relative(hint.text or "")
                if hint.tag != "HintPath" or hint.attrib or len(hint) or rel.suffix.lower() != ".dll":
                    raise Refused("Reference paths must name local DLLs inside the exported directory")
                if (target.parent / rel).exists() and not (tree / rel).exists():
                    copy_file(target.parent / rel, tree / rel)
    if len(props.intersection(("TargetFramework", "TargetFrameworks"))) != 1:
        raise Refused("Specify exactly one framework property")
    for path in files(target.parent, project=True):
        if path.suffix.lower() == ".cs":
            copy_file(path, tree / path.relative_to(target.parent))
            row["sourceFiles"] += 1
        elif path.suffix.lower() == ".resx":
            resources.add(path.relative_to(target.parent))
        elif path.suffix.lower() == ".resources" and path.relative_to(target.parent) not in resources:
            raise Refused("A binary resource has no explicit project declaration")
    for rel in resources:
        copy_file(target.parent / rel, tree / rel)
        if rel.suffix.lower() == ".resx":
            check_strings(tree / rel)
    if peers is None:
        row["resources"] = dict(expected=len(resources), verified=False)
    elif len(resources) != row["resources"]["expected"]:
        raise Refused("Resource files differ from the exported manifest")
    if not row["sourceFiles"]:
        raise Refused("Project contains no C# sources")
    ET.ElementTree(project).write(tree / target.name, encoding="utf-8")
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


def compiler_diagnostics(path, row):
    if not path.exists():
        return
    if direct(path).st_size > 16 * 1024 * 1024:
        raise Refused("Compiler diagnostics exceed the reporting limit")
    data = json.loads(path.read_bytes())
    if data["version"] != "2.1.0" or len(data["runs"]) != 1:
        raise Refused("Expected a Roslyn SARIF 2.1 report")
    # Never echo compiler messages, source snippets, URIs or absolute paths.
    issues = data["runs"][0].get("results", [])
    locations = []
    for finding in issues:
        if not re.fullmatch("CS[0-9]+", finding.get("ruleId", "")):
            continue
        for location in finding.get("locations", []):
            region = location.get("physicalLocation", {}).get("region", {})
            if len(locations) < 64 and isinstance(region.get("startLine"), int):
                locations.append(dict(code=finding["ruleId"], line=region["startLine"],
                                      column=region.get("startColumn")))
    row["sarif"] = dict(version=data["version"], results=len(issues), locations=locations)


def compile_project(project, packages, settings, home, env, flags, restore, check_artifact, row):
    config = settings["config"]
    args = [*flags, "-p:ImportDirectoryBuildProps=false", "-p:ImportDirectoryBuildTargets=false",
            "-p:ImportDirectoryPackagesProps=false", "-p:RunAnalyzers=false", "-p:EnableNETAnalyzers=false",
            "-p:DisableImplicitNuGetFallbackFolder=true", "-clp:NoSummary", "-v:minimal"]
    row["stage"] = "restore"
    row["restore"] = "failed"
    if not execute(restore(settings, project, home, packages, args), home, env, row):
        raise Refused("Offline restore failed. Check targeting packs and the approved local package feed")
    row["restore"] = "passed"
    row["stage"] = "compile"
    row["build"] = "failed"
    # Build only (no implicit restore). MSBuild reports references even when
    # compilation fails, so a type error need not be guessed from message text.
    outcome = home / "msbuild.json"
    sarif = home / "compiler.sarif"
    cmd = [settings["dotnet"], "msbuild", project, "-t:Build", "-p:Configuration=" + config,
           "-p:BuildProjectReferences=false", f"-p:ErrorLog={sarif}%2Cversion=2.1",
           "-getItem:ReferencePath,ProjectReference", "-getProperty:TargetPath,AssemblyName,TargetFramework",
           f"-getResultOutputFile:{outcome}", *args]
    passed = execute(cmd, home, env, row)
    row["build"] = "passed" if passed else "failed"
    compiler_diagnostics(sarif, row)
    result = json.loads(outcome.read_bytes()) if outcome.is_file() else {}
    required = {ref.attrib["Include"].casefold() for ref in ET.parse(project).iter("Reference")}
    resolved = result.get("Items", {}).get("ReferencePath", [])
    available = {Path(ref["Identity"]).stem.casefold() for ref in resolved}
    if "ReferencePath" in result.get("Items", {}) and required - available:
        row["unresolvedReferences"] = len(required - available)
        row["stage"] = "dependencies"
        raise Refused("Unresolved assembly references. Check the approved dependency directory")
    if not passed:
        raise Refused("Compilation failed. Review the compiler diagnostics before editing the exported source")
    if "sarif" not in row:
        raise Refused("No Roslyn report for the new build")
    row["stage"] = "artifact"
    properties = result.get("Properties", {})
    artifact = Path(properties.get("TargetPath", ""))
    if (not artifact.is_relative_to(project.parent / "bin") or artifact.suffix.lower() not in (".dll", ".exe")
            or artifact.resolve(strict=True) != artifact):
        raise Refused("MSBuild did not identify a new assembly in the isolated output directory")
    size = direct(artifact).st_size
    try:
        facts = check_artifact(artifact)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError):
        raise Refused("Unable to verify the new managed assembly with the private REA runtime") from None
    assembly = facts["assembly"]["name"]
    if not assembly or assembly != properties.get("AssemblyName"):
        raise Refused("The new assembly identity does not match the build")
    if "dependencies" not in row:
        row["stage"] = "resources"
        actual = facts["resources"]
        row["resources"]["actual"] = len(actual)
        if len(actual) != row["resources"]["expected"] or not all(r["embedded"] and r["data_sha256"] for r in actual):
            raise Refused("The compiled manifest does not account for the project's resources")
        hashes = collections.Counter(r["data_sha256"] for r in actual)
        for item in ET.parse(project).iter("EmbeddedResource"):
            resource = project.parent / item.get("Include")
            if resource.suffix.lower() != ".resx":
                with resource.open("rb") as source:
                    digest = hashlib.file_digest(source, "sha256").hexdigest()
                hashes[digest] -= 1
                if hashes[digest] < 0:
                    raise Refused("Compiled resource bytes differ from the supplied content")
        row["resources"]["verified"] = True
    row["stage"] = "artifact"
    row["artifact"] = dict(verified=True, assembly=assembly, bytes=size, sha256=facts["artifact"]["sha256"],
                           publicKey=bool(facts["assembly"]["public_key"]["token"]), retained=False)
    return artifact, facts, result


def publish(output, results, *, split_frameworks=False):
    if not output:
        return
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".verified-") as stage:
        bundle = Path(stage) / "result"
        for artifact, row in results:
            dest = (bundle / row["targetFramework"] if split_frameworks else bundle) / artifact.name
            copy_file(artifact, dest)
            with dest.open("rb") as stored:
                if hashlib.file_digest(stored, "sha256").hexdigest() != row["artifact"]["sha256"]:
                    raise Refused("The saved artifact does not match the verified build")
        bundle.rename(output)
        for _, row in results:
            row["artifact"]["retained"] = True


def project_row():
    return dict(project=None, sourceFiles=0, restore="not_run", build="not_run",
                artifact=dict(verified=False), diagnostics=[])


def verify_targets(project, output, packages, settings, home, env, flags, restore, inspect, report):
    xml = ET.parse(project)
    prop = xml.find(".//TargetFrameworks")
    targets = declared_frameworks(prop.text) if prop is not None else [None]
    original, = report["projects"]
    report["projects"] = []
    results = []
    for tfm in targets:
        row = dict(project_row(), sourceFiles=original["sourceFiles"], project=original["project"],
                   resources=dict(original["resources"]))
        report["projects"].append(row)
        options = flags
        work = home
        if tfm:
            # Select one declared SDK inner build at a time. A missing targeting
            # pack must not hide the outcome of a different framework.
            work = home / "targets" / tfm
            work.mkdir(parents=True)
            row["targetFramework"] = tfm
            options = [*flags, "-p:TargetFramework=" + tfm, "-p:TargetFrameworks=" + tfm]
        try:
            artifact, facts, outcome = compile_project(project, packages, settings, work, env, options,
                                                       restore, inspect, row)
            if tfm and (outcome["Properties"]["TargetFramework"] != tfm or framework(facts) != tfm):
                raise Refused("Target framework differs between declaration, build and managed artifact")
            row["stage"] = "verified"
            results.append((artifact, row))
        except Refused as exc:
            row["diagnostic"] = str(exc)
            row["artifact"] = dict(verified=False)
            if report["stage"] == "input":
                report["stage"] = row["stage"]
    if len(results) != len(targets):
        if prop is None:
            raise Refused(report["projects"][0]["diagnostic"])
        raise Refused("At least one framework failed verification. No target was published")
    report["stage"] = "artifact"
    publish(output, results, split_frameworks=prop is not None)
    report["stage"] = "verified"


def run(args, found, data_path, sdk_environment, restore, check_artifact, group):
    row = project_row()
    report = dict(ok=False, stage="input", projects=[] if group else [row])
    exporting = args.action in ("reconstruct", "reconstruct-set")
    try:
        if (not args.project or args.method or args.evidence or args.sarif or args.baseline
                or (exporting and (not args.output or args.feed)) or (not exporting and args.references)):
            raise Refused("Check the input and options for this action")
        target = data_path(args.project, None if group else {".dll", ".exe"} if exporting else {".csproj"})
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
            settings = dict(found, config=args.config)
            if group:
                group.run(exporting, target, output, refs, feed, settings, home, env, flags, restore, check_artifact, report)
            elif exporting:
                export(target, output, refs, found, home, env, report)
            else:
                row["project"] = target.relative_to(ROOT).as_posix()
                project = project_snapshot(target, home / "source", row)
                packages = local_feed(feed, home)
                verify_targets(project, output, packages, settings, home, env, flags, restore, check_artifact, report)
        report["ok"] = True
    except Refused as exc:
        report["diagnostic"] = str(exc)
    except (OSError, ValueError, TypeError, KeyError, ET.ParseError, zipfile.BadZipFile, subprocess.SubprocessError):
        report["diagnostic"] = "Check the selected project, dependencies and a new writable output directory"
    print(json.dumps(report))
    return 0 if report["ok"] else 1
