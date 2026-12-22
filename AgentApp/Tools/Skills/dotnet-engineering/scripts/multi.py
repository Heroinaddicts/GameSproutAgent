"""Export reviewed DLL sets and verify their project references in a fresh SDK tree."""
import graphlib
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import rebuild as b
from rebuild import Refused, framework


MAX_LIBRARIES = 32
MANIFEST = "reconstruction.json"
PUBLIC_ONLY = "System.Runtime.CompilerServices.NullablePublicOnlyAttribute"


def name(value):
    if (not isinstance(value, str) or len(value) > 180 or len(b.relative(value).parts) != 1
            or not re.fullmatch(r"[\w][\w +.-]*", value)
            or re.fullmatch(r"(?i)(?:NUL|PRN|CON|AUX|LPT\d|COM\d)(?:\..*)?", value)):
        raise Refused("Use assemblies with unambiguous ordinary names")
    return value


def fingerprint(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def resources(facts):
    observed = {}
    for item in facts["resources"]:
        key = name(item["name"])
        if (not item["embedded"] or not item["data_sha256"] or key in observed
                or item["visibility"] not in ("public", "private")):
            raise Refused("Cannot attest linked, ambiguous or incomplete resources")
        observed[key] = dict(sha256=item["data_sha256"], bytes=item["data_length"], visibility=item["visibility"])
    return observed


def graph(rows, report):
    edges = {key: row["dependencies"] for key, row in rows.items()}
    report["graph"] = dict(edges=edges, order=[])
    if any(dep not in rows for deps in edges.values() for dep in deps):
        report["stage"] = "dependencies"
        raise Refused("The project set is missing required members")
    try:
        order = list(graphlib.TopologicalSorter(edges).static_order())
    except graphlib.CycleError as exc:
        report["stage"] = "cycle"
        report["graph"]["cycle"] = exc.args[1]
        raise Refused("Circular project references prevent a clean build") from None
    report["graph"]["order"] = order
    return order


def inspect_inputs(target, refs, home, inspect, report):
    source = home / "assemblies"
    source.mkdir()
    inputs, peers, identities = {}, {}, {}
    size = 0
    for folder in (target, refs):
        if not folder:
            continue
        b.direct(folder, directory=True)
        for original in sorted(folder.glob("*.dll")):
            size += b.direct(original).st_size
            if size > b.LIMIT or len(identities) >= MAX_LIBRARIES:
                raise Refused("The selected DLL set exceeds the count or size limit")
            copy = source / "snapshot.tmp"
            b.copy_file(original, copy)
            facts = inspect(copy)
            if facts["coverage"]["state"] != "complete":
                raise Refused("REA could not enumerate all managed metadata")
            identity = facts["assembly"]
            key = name(identity["name"])
            if key.casefold() in identities:
                report["stage"] = "conflict"
                raise Refused("Duplicate assembly identity across input or reference directories")
            identities[key.casefold()] = key
            copy.rename(source / (key + ".dll"))
            (inputs if folder == target else peers)[key] = facts
    if not inputs:
        raise Refused("Select a non-empty directory of managed DLLs")
    rows = {}
    for key, facts in inputs.items():
        deps = []
        for ref in facts["references"]:
            actual = identities.get(ref["name"].casefold())
            if actual:
                bound = (inputs.get(actual) or peers[actual])["assembly"]
                if (bound["version"] != ref["version"] or bound["culture"] != ref["culture"]
                        or bound["public_key"]["token"] != ref["public_key_or_token"]["token"]):
                    report["stage"] = "conflict"
                    raise Refused("A reference conflicts with its supplied assembly identity")
                if actual in inputs:
                    deps.append(actual)
        rows[key] = dict(b.project_row(), assembly=key, targetFramework=framework(facts),
                         sourceSha256=facts["artifact"]["sha256"],
                         sourcePublicKey=bool(facts["assembly"]["public_key"]["token"]),
                         dependencies=sorted(set(deps)), stage="input")
        report["projects"].append(rows[key])
    return source, inputs, peers, rows


def bind_resources(project, xml, original):
    # Pin the logical name and culture instead of letting the SDK interpret
    # a suffix such as ".sr" as a satellite assembly language.
    resource_files = {}
    for entry in xml.iter("EmbeddedResource"):
        rel = b.relative(entry.get("Include", ""))
        key = entry.get("LogicalName", rel.name)
        if key not in original or key in resource_files:
            raise Refused("Unexpected or duplicate embedded resource")
        resource_files[key] = rel
        entry.set("WithCulture", "false")
        entry.set("LogicalName", key)
    for path in b.files(project.parent):
        if path.suffix.lower() not in (".resx", ".resources") or path.relative_to(project.parent) in resource_files.values():
            continue
        rel = path.relative_to(project.parent)
        key = ".".join(rel.with_suffix(".resources").parts)
        if key not in original or key in resource_files:
            raise Refused("Cannot associate an exported resource with its manifest entry")
        resource_files[key] = rel
        ET.SubElement(ET.SubElement(xml, "ItemGroup"), "EmbeddedResource", Include=rel.as_posix(),
                      LogicalName=key, WithCulture="false")
    if set(resource_files) != set(original):
        raise Refused("The export omitted one or more managed resources")
    for key, rel in resource_files.items():
        if rel.suffix.lower() != ".resx" and fingerprint(project.parent / rel) != original[key]["sha256"]:
            raise Refused("An exported binary resource differs from its source")
    if resource_files:
        ET.SubElement(xml.find("PropertyGroup"), "EnableDefaultEmbeddedResourceItems").text = "false"
    return {rel.as_posix(): fingerprint(project.parent / rel) for rel in resource_files.values()}


def export_set(target, output, refs, settings, home, env, inspect, report):
    report["stage"] = "toolchain"
    tool = b.probe(settings["dotnet"])
    if not tool["ready"]:
        raise Refused(tool["reason"])
    report["stage"] = "input"
    source, inputs, peers, rows = inspect_inputs(target, refs, home, inspect, report)
    order = graph(rows, report)
    report["stage"] = "export"
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".export-set-") as stage:
        tree = Path(stage) / "projects"
        records = {}
        for key in order:
            row, facts = rows[key], inputs[key]
            folder = tree / key
            folder.mkdir(parents=True)
            row["stage"] = "export"
            if not b.execute([settings["dotnet"], tool["path"], "--disable-updatecheck", "-p",
                              "-o", folder, "-r", source, source / (key + ".dll")], home, env, row):
                raise Refused("ILSpyCmd could not export the complete assembly set")
            project = b.exported_project(folder, row)
            xml = b.read_xml(project)
            if (project.name != key + ".csproj" or xml.findtext(".//TargetFramework") != row["targetFramework"]
                    or xml.findtext(".//AssemblyName", key) != key):
                raise Refused("The exported assembly or target framework differs from REA metadata")
            row["project"] = (output / project.relative_to(tree)).relative_to(b.ROOT).as_posix()
            row["resources"] = dict(expected=len(facts["resources"]), verified=False)
            # Preserve the original ILSpy project; the sibling build project
            # contains only relative peer references and explicit resource names.
            b.copy_file(project, tree / "original-projects" / (key + ".xml"))
            for group in xml.findall("ItemGroup"):
                for item in group.findall("Reference"):
                    reference = item.get("Include")
                    if reference in row["dependencies"]:
                        group.remove(item)
                    elif reference in peers:
                        dest = Path("references") / (reference + ".dll")
                        b.copy_file(source / dest.name, folder / dest)
                        item.clear()
                        item.set("Include", reference)
                        ET.SubElement(item, "HintPath").text = dest.as_posix()
                    elif item.find("HintPath") is not None:
                        raise Refused("The export refers to an unapproved assembly location")
            if row["dependencies"]:
                group = ET.SubElement(xml, "ItemGroup")
                for dep in row["dependencies"]:
                    ET.SubElement(group, "ProjectReference", Include=f"../{dep}/{dep}.csproj")
            original = resources(facts)
            files = bind_resources(project, xml, original)
            ET.indent(xml)
            ET.ElementTree(xml).write(project, encoding="utf-8")
            reserved = [attr["value_sha256"] for attr in facts["attributes"]
                        if attr["parent_token"] == facts["module"]["token"] and attr["type_name"] == PUBLIC_ONLY]
            if len(reserved) > 1:
                raise Refused("Ambiguous compiler-owned module metadata")
            records[key] = dict(sourceSha256=row["sourceSha256"], targetFramework=row["targetFramework"],
                                dependencies=row["dependencies"], resources=original, resourceFiles=files,
                                compilerAttributeSha256=next(iter(reserved), None), sourcePublicKey=row["sourcePublicKey"])
            row["stage"] = "exported"
        with (tree / MANIFEST).open("x", encoding="utf8") as stream:
            json.dump(dict(version=1, projects=records), stream, indent=2)
        tree.rename(output)
    report["stage"] = "exported"


def run(exporting, target, output, refs, feed, settings, home, env, flags, restore, inspect, report):
    if exporting:
        export_set(target, output, refs, settings, home, env, inspect, report)
    else:
        verify_set(target, output, feed, settings, home, env, flags, restore, inspect, report)


# This fixed SDK-only syntax pass has no reference to any input assembly.
# It runs on the temporary build snapshot before MSBuild sees the project.
SYNTAX_PASS = r"""
using System;
using System.IO;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

string changed = null;
foreach (string path in Directory.EnumerateFiles(args[0], "*.cs", SearchOption.AllDirectories)) {
    var text = File.ReadAllText(path);
    var unit = CSharpSyntaxTree.ParseText(text).GetCompilationUnitRoot();
    foreach (var list in unit.AttributeLists) {
        if (list.ContainsDiagnostics || list.Target?.Identifier.ValueText != "module" ||
            list.Attributes.Count != 1 || list.ContainsDirectives) continue;
        var attr = list.Attributes.Single();
        var identifier = attr.Name.ToString();
        if (identifier.EndsWith("Attribute", StringComparison.Ordinal)) identifier = identifier[..^9];
        if (identifier == "NullablePublicOnly" && unit.Usings.Any(u => u.Alias == null &&
             u.Name?.ToString() == "System.Runtime.CompilerServices"))
            identifier = "System.Runtime.CompilerServices." + identifier;
        if (identifier != "System.Runtime.CompilerServices.NullablePublicOnly" ||
            attr.ArgumentList?.Arguments.Count != 1 ||
            attr.ArgumentList.Arguments[0].Expression is not LiteralExpressionSyntax literal ||
            literal.Token.Value is not bool) continue;
        if (changed != null) return 1;
        // Preserve all line positions for the Roslyn diagnostics.
        var chars = text.ToCharArray();
        for (int i = list.SpanStart; i < list.Span.End; ++i)
            if (chars[i] != '\r' && chars[i] != '\n') chars[i] = ' ';
        File.WriteAllText(path, new string(chars));
        changed = Path.GetRelativePath(args[0], path);
    }
}
Console.Write(changed);
return 0;
"""


def compiler_snapshot(project, settings, home, env, row, evidence):
    work = home / "roslyn"
    worker = work / "syntax.dll"
    versions = {tuple(map(int, v.split("-")[0].split("."))): tools["roslyn"]
                for v, tools in settings["sdks"].items() if tools["roslyn"]}
    if not versions or not re.fullmatch("[0-9a-f]{64}", evidence):
        raise Refused("Expected an installed Roslyn SDK and module attribute evidence")
    sdk = Path(versions[max(versions)]).parent
    runtime = sdk / "csc.runtimeconfig.json"
    if not worker.exists():
        work.mkdir()
        source = work / "Syntax.cs"
        source.write_text(SYNTAX_PASS, encoding="utf-8")
        framework = json.loads(runtime.read_bytes())["runtimeOptions"]["framework"]
        shared = Path(settings["dotnet"]).parent / "shared" / "Microsoft.NETCore.App" / framework["version"]
        assemblies = [shared / (key + ".dll") for key in ("System.Private.CoreLib", "System.Runtime",
                      "System.Collections.Immutable", "System.Linq", "System.Console", "System.Collections")]
        for key in ("Microsoft.CodeAnalysis", "Microsoft.CodeAnalysis.CSharp"):
            b.copy_file(sdk / (key + ".dll"), work / (key + ".dll"))
            assemblies.append(work / (key + ".dll"))
        command = [settings["dotnet"], sdk / "csc.dll", "-noconfig", "-nostdlib", "-target:exe",
                   "-out:" + str(worker), *("-r:" + str(dll) for dll in assemblies), source]
        if not b.execute(command, work, env, row):
            raise Refused("Could not prepare the SDK Roslyn metadata check")
    result = subprocess.run([settings["dotnet"], "exec", "--runtimeconfig", runtime, worker, project.parent],
                            cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
    if result.returncode:
        raise Refused("Ambiguous compiler-owned module metadata")
    if result.stdout:
        rel = b.relative(result.stdout.decode("utf-8"))
        row["compilerMetadata"] = dict(attribute=PUBLIC_ONLY, count=1, valueSha256=evidence,
                                       originalSha256=fingerprint(b.ROOT / Path(row["project"]).parent / rel),
                                       snapshotSha256=fingerprint(project.parent / rel))


def read_set(target, home, report):
    b.direct(target, directory=True)
    manifest = target / MANIFEST
    if b.direct(manifest).st_size > 4 * 1024 * 1024:
        raise Refused("The reconstruction inventory is too large")
    inventory = json.loads(manifest.read_bytes())
    records = inventory["projects"]
    if inventory["version"] != 1 or not isinstance(records, dict) or not 1 <= len(records) <= MAX_LIBRARIES:
        raise Refused("Expected a current reconstruction inventory")
    if len({name(key).casefold() for key in records}) != len(records):
        report["stage"] = "conflict"
        raise Refused("Conflicting assembly names")
    projects, rows = {}, {}
    expected = {Path(f"../{dep}/{dep}.csproj"): dep for dep in records}
    members = {k.casefold() for k in records}
    for key, record in records.items():
        folder = target / key
        project = folder / (key + ".csproj")
        if not project.is_file():
            report["stage"] = "dependencies"
            raise Refused("A required project is missing")
        b.direct(folder, directory=True)
        xml = b.read_xml(project)
        tfm = xml.findtext(".//TargetFramework")
        if (xml.findtext(".//AssemblyName", key) != key or not tfm or tfm != record["targetFramework"]
                or not re.fullmatch(r"net(?:standard|coreapp)?\d+(\.\d+)?", tfm)):
            report["stage"] = "conflict"
            raise Refused("The assembly name or target framework does not match its source")
        refs = [Path(item.get("Include", "")) for item in xml.iter("ProjectReference")]
        if len(set(refs)) != len(refs) or any(p not in expected for p in refs):
            raise Refused("Missing, duplicate or unapproved peer project reference")
        if any(item.get("Include", "").casefold() in members or
               Path(item.findtext("HintPath") or "").stem.casefold() in members for item in xml.iter("Reference")):
            raise Refused("Use the peer project, not an old DLL, inside the reconstructed set")
        if not re.fullmatch("[0-9a-f]{64}", record["sourceSha256"]) or type(record["sourcePublicKey"]) is not bool:
            raise Refused("Invalid assembly identity record")
        row = dict(b.project_row(), project=project.relative_to(b.ROOT).as_posix(), assembly=key, stage="input",
                   sourceSha256=record["sourceSha256"], sourcePublicKey=record["sourcePublicKey"],
                   dependencies=sorted(expected[p] for p in refs), targetFramework=tfm,
                   resources=dict(expected=len(record["resources"]), verified=False))
        report["projects"].append(row)
        rows[key] = row
        report["stage"] = "resources"
        declared = {b.relative(entry.get("Include", "")).as_posix() for entry in xml.iter("EmbeddedResource")}
        if declared != set(record["resourceFiles"]) or len(declared) != len(record["resources"]):
            raise Refused("Resource declarations differ from the exported inventory")
        for rel, digest in record["resourceFiles"].items():
            file = folder / rel
            if (not file.is_file() or file.resolve(strict=True) != file or b.direct(file).st_size > b.LIMIT
                    or fingerprint(file) != digest):
                raise Refused("An exported resource is missing or changed")
        report["stage"] = "input"
        projects[key] = b.project_snapshot(project, home / "source" / key, row, expected)
    order = graph(rows, report)
    for key, row in rows.items():
        record = records[key]
        if row["dependencies"] != record["dependencies"]:
            report["stage"] = "dependencies"
            raise Refused("The project graph differs from the exported references")
    return order, records, projects, rows


def verify_set(target, output, feed, settings, home, env, flags, restore, inspect, report):
    order, records, projects, rows = read_set(target, home, report)
    packages = b.local_feed(feed, home)
    results = []
    reachable = {}
    for key in order:
        project, record, row = projects[key], records[key], rows[key]
        blocked = [k for k in row["dependencies"] if rows[k]["stage"] != "verified"]
        if blocked:
            row.update(stage="blocked", blockedBy=blocked)
            continue
        work = home / "checks" / key
        work.mkdir(parents=True)
        try:
            if record["compilerAttributeSha256"] is not None:
                row["stage"] = "toolchain"
                compiler_snapshot(project, settings, home, env, row, record["compilerAttributeSha256"])
            artifact, facts, outcome = b.compile_project(project, packages, settings, work, env, flags,
                                                        restore, inspect, row)
            if (facts["coverage"]["state"] != "complete" or facts["assembly"]["name"] != key
                    or framework(facts) != row["targetFramework"]):
                raise Refused("The assembly name or framework differs from the source")
            actual = {Path(ref["FullPath"]) for ref in outcome["Items"]["ProjectReference"]}
            # The SDK may add transitive ProjectReference items after restore.
            # All direct peers are mandatory and every extra edge must be reachable.
            direct = {projects[dep] for dep in row["dependencies"]}
            reachable[key] = direct.union(*(reachable[dep] for dep in row["dependencies"]))
            if not direct <= actual <= reachable[key]:
                row["stage"] = "dependencies"
                raise Refused("MSBuild did not resolve the expected project references")
            row["transitiveReferences"] = sorted(p.stem for p in actual - direct)
            row["stage"] = "resources"
            rebuilt = resources(facts)
            row["resources"]["actual"] = len(rebuilt)
            if rebuilt != record["resources"]:
                raise Refused("Rebuilt resource identity, visibility or content differs from the source")
            row["resources"]["verified"] = True
            row["stage"] = "verified"
            results.append((artifact, row))
        except Refused as exc:
            row["artifact"] = dict(verified=False)
            row["diagnostic"] = str(exc)
            if report["stage"] == "input":
                report["stage"] = row["stage"]
    if len(results) != len(rows):
        raise Refused("One or more projects failed verification. No artifacts were published")
    report["stage"] = "artifact"
    b.publish(output, results)
    report["stage"] = "verified"
